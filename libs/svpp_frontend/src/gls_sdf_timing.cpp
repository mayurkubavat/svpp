// =============================================================================
// gls_sdf_timing.cpp — IEEE 1800-2023 §29 UDP & §30-§31 Specify Lowering
// =============================================================================
//
// Extracts and lowers:
//   1. IEEE 1800-2023 §29 `primitive ... endprimitive` combinational and
//      sequential User-Defined Primitive (UDP) truth tables and instances.
//   2. IEEE 1800-2023 §30 `specify ... endspecify` module paths (`=>`, `*>`,
//      edge-sensitive, conditional `if (...)` / `ifnone`), `specparam`,
//      `PATHPULSE$` reject/error limits, and `pulsestyle_ondetect`/`onevent`.
//   3. IEEE 1800-2023 §31 system timing checks (`$setup`, `$hold`, `$setuphold`,
//      `$recovery`, `$removal`, `$recrem`, `$width`, `$period`, `$skew`,
//      `$nochange`), notifier registers, and §31.9 `delayed_*` signals.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "lower_internal.hpp"
#include "svpp/frontend/gls_sdf.hpp"

namespace svpp::frontend::detail {

namespace {

[[nodiscard]] std::optional<double> ParseSvNumber(std::string_view text) noexcept {
  if (text.empty()) {
    return std::nullopt;
  }
  std::string tmp;
  tmp.reserve(text.size());
  for (char c : text) {
    if (c != '_') {
      tmp.push_back(c);
    }
  }
  char* end = nullptr;
  const double v = std::strtod(tmp.c_str(), &end);
  if (end == tmp.c_str() || *end != '\0' || !std::isfinite(v)) {
    return std::nullopt;
  }
  return v;
}

struct ParsedSpecifyPath {
  std::vector<std::string> src_ports;
  std::vector<std::string> dst_ports;
  ir::GlsEdgeKind src_edge = ir::GlsEdgeKind::kAny;
  bool is_full = false;
  bool is_edge_sensitive = false;
  bool is_ifnone = false;
  std::vector<std::string> cond_tokens;
  ir::DelayTuple delays;
};

struct ParsedTimingEvent {
  std::string port;
  ir::GlsEdgeKind edge = ir::GlsEdgeKind::kAny;
  std::vector<std::string> cond_tokens;
};

struct ParsedTimingCheck {
  ir::TimingCheckKind kind = ir::TimingCheckKind::kSetup;
  ParsedTimingEvent ref_ev;
  ParsedTimingEvent data_ev;
  ir::DelayTriplet limit1;
  ir::DelayTriplet limit2;
  std::string notifier;
  std::vector<std::string> timestamp_cond_tokens;
  std::vector<std::string> timecheck_cond_tokens;
  std::string delayed_ref;
  std::string delayed_data;
  bool event_based_flag = false;
  bool remain_active_flag = false;
};

struct ParsedModuleSpecify {
  std::unordered_map<std::string, ir::DelayTriplet> specparams;
  std::optional<std::pair<ir::DelayTriplet, ir::DelayTriplet>> default_pathpulse;
  std::unordered_map<std::string, std::pair<ir::DelayTriplet, ir::DelayTriplet>> pair_pathpulse;
  std::unordered_map<std::string, ir::PulseStyle> pulse_styles;
  std::vector<ParsedSpecifyPath> paths;
  std::vector<ParsedTimingCheck> timing_checks;
};

class SpecifyTokenParser {
 public:
  SpecifyTokenParser(std::span<const lang::Token> toks, size_t start, size_t end,
                     ParsedModuleSpecify& out)
      : toks_(toks), pos_(start), end_(end), out_(out) {}

  void ParseBlock() {
    while (pos_ < end_) {
      const std::string& t = toks_[pos_].text;
      if (t == "specparam") {
        ++pos_;
        ParseSpecparam();
      } else if (t == "pulsestyle_ondetect" || t == "pulsestyle_onevent") {
        const ir::PulseStyle style =
            (t == "pulsestyle_ondetect") ? ir::PulseStyle::kOnDetect : ir::PulseStyle::kOnEvent;
        ++pos_;
        while (pos_ < end_ && toks_[pos_].text != ";") {
          if (toks_[pos_].kind == lang::TokenKind::kIdent) {
            out_.pulse_styles[toks_[pos_].text] = style;
          }
          ++pos_;
        }
        if (pos_ < end_ && toks_[pos_].text == ";") {
          ++pos_;
        }
      } else if (t == "showcancelled" || t == "noshowcancelled") {
        SkipToSemicolon();
      } else if (!t.empty() && t[0] == '$') {
        ParseTimingCheck();
      } else if (t == "if" || t == "ifnone" || t == "(") {
        ParsePathDecl();
      } else {
        ++pos_;
      }
    }
  }

 private:
  void SkipToSemicolon() {
    while (pos_ < end_ && toks_[pos_].text != ";") {
      ++pos_;
    }
    if (pos_ < end_ && toks_[pos_].text == ";") {
      ++pos_;
    }
  }

  [[nodiscard]] std::optional<double> ParseSignedScalar() {
    double sign = 1.0;
    if (pos_ < end_ && toks_[pos_].text == "-") {
      sign = -1.0;
      ++pos_;
    } else if (pos_ < end_ && toks_[pos_].text == "+") {
      ++pos_;
    }
    if (pos_ >= end_) {
      return std::nullopt;
    }
    const std::string& txt = toks_[pos_].text;
    if (const auto v = ParseSvNumber(txt); v.has_value()) {
      ++pos_;
      return sign * (*v);
    }
    if (const auto it = out_.specparams.find(txt); it != out_.specparams.end()) {
      ++pos_;
      return sign * it->second.Select(ir::MtmCorner::kTyp);
    }
    return std::nullopt;
  }

  [[nodiscard]] ir::DelayTriplet ParseTripletExpr() {
    // Handles `val`, `min:typ:max`, `specparam_name`, or `(-2 : -1 : -0.5)`.
    if (pos_ < end_ && toks_[pos_].kind == lang::TokenKind::kIdent) {
      if (const auto it = out_.specparams.find(toks_[pos_].text); it != out_.specparams.end()) {
        if (pos_ + 1u >= end_ || toks_[pos_ + 1u].text != ":") {
          ++pos_;
          return it->second;
        }
      }
    }
    const auto v0 = ParseSignedScalar();
    if (!v0.has_value()) {
      return ir::DelayTriplet{};
    }
    if (pos_ < end_ && toks_[pos_].text == ":") {
      ++pos_;
      const auto v1 = ParseSignedScalar();
      std::optional<double> v2;
      if (pos_ < end_ && toks_[pos_].text == ":") {
        ++pos_;
        v2 = ParseSignedScalar();
      }
      return ir::DelayTriplet{.min_val = v0, .typ_val = v1, .max_val = v2};
    }
    return ir::DelayTriplet::Single(*v0);
  }

  void ParseSpecparam() {
    while (pos_ < end_ && toks_[pos_].text != ";") {
      if (toks_[pos_].kind != lang::TokenKind::kIdent) {
        ++pos_;
        continue;
      }
      const std::string name = toks_[pos_++].text;
      if (pos_ >= end_ || toks_[pos_].text != "=") {
        continue;
      }
      ++pos_;  // '='
      if (name.starts_with("PATHPULSE$")) {
        ir::DelayTriplet rej;
        ir::DelayTriplet err;
        if (pos_ < end_ && toks_[pos_].text == "(") {
          ++pos_;
          rej = ParseTripletExpr();
          if (pos_ < end_ && toks_[pos_].text == ",") {
            ++pos_;
            err = ParseTripletExpr();
          } else {
            err = rej;
          }
          if (pos_ < end_ && toks_[pos_].text == ")") {
            ++pos_;
          }
        } else {
          rej = ParseTripletExpr();
          err = rej;
        }
        if (name == "PATHPULSE$") {
          out_.default_pathpulse = std::make_pair(rej, err);
        } else {
          // `PATHPULSE$src$dst` -> key `"src$dst"`.
          out_.pair_pathpulse[name.substr(10u)] = std::make_pair(rej, err);
        }
      } else {
        if (pos_ < end_ && toks_[pos_].text == "(") {
          ++pos_;
          out_.specparams[name] = ParseTripletExpr();
          if (pos_ < end_ && toks_[pos_].text == ")") {
            ++pos_;
          }
        } else {
          out_.specparams[name] = ParseTripletExpr();
        }
      }
      if (pos_ < end_ && toks_[pos_].text == ",") {
        ++pos_;
      }
    }
    if (pos_ < end_ && toks_[pos_].text == ";") {
      ++pos_;
    }
  }

  void ParsePathDecl() {
    ParsedSpecifyPath p;
    if (pos_ < end_ && toks_[pos_].text == "if") {
      ++pos_;
      if (pos_ < end_ && toks_[pos_].text == "(") {
        ++pos_;
        int depth = 1;
        while (pos_ < end_ && depth > 0) {
          if (toks_[pos_].text == "(") {
            ++depth;
          } else if (toks_[pos_].text == ")") {
            --depth;
            if (depth == 0) {
              ++pos_;
              break;
            }
          }
          p.cond_tokens.push_back(toks_[pos_].text);
          ++pos_;
        }
      }
    } else if (pos_ < end_ && toks_[pos_].text == "ifnone") {
      p.is_ifnone = true;
      ++pos_;
    }
    if (pos_ >= end_ || toks_[pos_].text != "(") {
      SkipToSemicolon();
      return;
    }
    ++pos_;  // '('

    if (pos_ < end_ && (toks_[pos_].text == "posedge" || toks_[pos_].text == "negedge")) {
      p.is_edge_sensitive = true;
      p.src_edge =
          (toks_[pos_].text == "posedge") ? ir::GlsEdgeKind::kPosedge : ir::GlsEdgeKind::kNegedge;
      ++pos_;
    }

    // Collect source port(s) until `=>` or `*>` (which may lex as `*` followed by `>`).
    auto at_full_arrow = [&]() noexcept -> bool {
      return (pos_ < end_ && toks_[pos_].text == "*>") ||
             (pos_ + 1u < end_ && toks_[pos_].text == "*" && toks_[pos_ + 1u].text == ">");
    };
    while (pos_ < end_ && toks_[pos_].text != "=>" && !at_full_arrow() && toks_[pos_].text != ";") {
      if (toks_[pos_].kind == lang::TokenKind::kIdent) {
        p.src_ports.push_back(toks_[pos_].text);
      }
      ++pos_;
    }
    if (pos_ >= end_ || (toks_[pos_].text != "=>" && !at_full_arrow())) {
      SkipToSemicolon();
      return;
    }
    if (at_full_arrow()) {
      p.is_full = true;
      pos_ += (toks_[pos_].text == "*>") ? 1u : 2u;
    } else {
      p.is_full = false;
      ++pos_;  // `=>`
    }

    // Destination port(s): either `(q +: d)` / `(q -: d)` / `(q : d)` or `y1, y2`.
    if (pos_ < end_ && toks_[pos_].text == "(") {
      p.is_edge_sensitive = true;
      ++pos_;
      int depth = 1;
      bool before_colon = true;
      while (pos_ < end_ && depth > 0) {
        const std::string& tx = toks_[pos_].text;
        if (tx == "(") {
          ++depth;
        } else if (tx == ")") {
          --depth;
          if (depth == 0) {
            ++pos_;
            break;
          }
        } else if (tx == ":" || tx == "+:" || tx == "-:") {
          before_colon = false;
        } else if (before_colon && toks_[pos_].kind == lang::TokenKind::kIdent) {
          p.dst_ports.push_back(tx);
        }
        ++pos_;
      }
    } else {
      while (pos_ < end_ && toks_[pos_].text != ")" && toks_[pos_].text != ";") {
        if (toks_[pos_].kind == lang::TokenKind::kIdent) {
          p.dst_ports.push_back(toks_[pos_].text);
        }
        ++pos_;
      }
    }
    if (pos_ < end_ && toks_[pos_].text == ")") {
      ++pos_;
    }
    if (pos_ >= end_ || toks_[pos_].text != "=") {
      SkipToSemicolon();
      return;
    }
    ++pos_;  // '='

    if (pos_ < end_ && toks_[pos_].text == "(") {
      ++pos_;
      while (pos_ < end_ && toks_[pos_].text != ")" && toks_[pos_].text != ";") {
        ir::DelayTriplet tri = ParseTripletExpr();
        if (tri.HasAny()) {
          p.delays.values.push_back(tri);
        }
        if (pos_ < end_ && toks_[pos_].text == ",") {
          ++pos_;
        } else if (pos_ < end_ && toks_[pos_].text != ")") {
          ++pos_;
        }
      }
      if (pos_ < end_ && toks_[pos_].text == ")") {
        ++pos_;
      }
    } else {
      ir::DelayTriplet tri = ParseTripletExpr();
      if (tri.HasAny()) {
        p.delays.values.push_back(tri);
      }
    }
    if (pos_ < end_ && toks_[pos_].text == ";") {
      ++pos_;
    }
    if (!p.src_ports.empty() && !p.dst_ports.empty()) {
      out_.paths.push_back(std::move(p));
    }
  }

  [[nodiscard]] ParsedTimingEvent ParseTimingEventSlice(size_t s, size_t e) {
    ParsedTimingEvent ev;
    size_t i = s;
    if (i < e && toks_[i].text == "posedge") {
      ev.edge = ir::GlsEdgeKind::kPosedge;
      ++i;
    } else if (i < e && toks_[i].text == "negedge") {
      ev.edge = ir::GlsEdgeKind::kNegedge;
      ++i;
    } else if (i < e && toks_[i].text == "edge") {
      ev.edge = ir::GlsEdgeKind::kAny;
      ++i;
      if (i < e && toks_[i].text == "[") {
        while (i < e && toks_[i].text != "]") {
          if (toks_[i].text == "01") {
            ev.edge = ir::GlsEdgeKind::kEdge01;
          } else if (toks_[i].text == "10") {
            ev.edge = ir::GlsEdgeKind::kEdge10;
          }
          ++i;
        }
        if (i < e) {
          ++i;
        }
      }
    }
    if (i < e && toks_[i].kind == lang::TokenKind::kIdent) {
      ev.port = toks_[i++].text;
    }
    // Optional `&&& cond`
    if (i < e && toks_[i].text == "&&&") {
      ++i;
      while (i < e) {
        ev.cond_tokens.push_back(toks_[i++].text);
      }
    } else if (i + 1u < e && toks_[i].text == "&&" && toks_[i + 1u].text == "&") {
      i += 2u;
      while (i < e) {
        ev.cond_tokens.push_back(toks_[i++].text);
      }
    }
    return ev;
  }

  [[nodiscard]] ir::DelayTriplet ParseTripletFromSlice(size_t s, size_t e) {
    const size_t saved_pos = pos_;
    const size_t saved_end = end_;
    pos_ = s;
    end_ = e;
    ir::DelayTriplet tri = ParseTripletExpr();
    pos_ = saved_pos;
    end_ = saved_end;
    return tri;
  }

  [[nodiscard]] std::string ExtractIdentFromSlice(size_t s, size_t e) const {
    for (size_t i = s; i < e; ++i) {
      if (toks_[i].kind == lang::TokenKind::kIdent) {
        return toks_[i].text;
      }
    }
    return {};
  }

  [[nodiscard]] std::vector<std::string> ExtractTokensFromSlice(size_t s, size_t e) const {
    std::vector<std::string> out;
    for (size_t i = s; i < e; ++i) {
      out.push_back(toks_[i].text);
    }
    return out;
  }

  void ParseTimingCheck() {
    const std::string name = toks_[pos_++].text;
    std::optional<ir::TimingCheckKind> kind;
    if (name == "$setup") {
      kind = ir::TimingCheckKind::kSetup;
    } else if (name == "$hold") {
      kind = ir::TimingCheckKind::kHold;
    } else if (name == "$setuphold") {
      kind = ir::TimingCheckKind::kSetupHold;
    } else if (name == "$recovery") {
      kind = ir::TimingCheckKind::kRecovery;
    } else if (name == "$removal") {
      kind = ir::TimingCheckKind::kRemoval;
    } else if (name == "$recrem") {
      kind = ir::TimingCheckKind::kRecRem;
    } else if (name == "$width") {
      kind = ir::TimingCheckKind::kWidth;
    } else if (name == "$period") {
      kind = ir::TimingCheckKind::kPeriod;
    } else if (name == "$skew") {
      kind = ir::TimingCheckKind::kSkew;
    } else if (name == "$timeskew") {
      kind = ir::TimingCheckKind::kTimeSkew;
    } else if (name == "$fullskew") {
      kind = ir::TimingCheckKind::kFullSkew;
    } else if (name == "$nochange") {
      kind = ir::TimingCheckKind::kNoChange;
    }

    if (!kind.has_value() || pos_ >= end_ || toks_[pos_].text != "(") {
      SkipToSemicolon();
      return;
    }
    ++pos_;  // '('

    // Split top-level comma-separated argument slices (preserving empty slots like `, , ,`).
    std::vector<std::pair<size_t, size_t>> args;
    size_t arg_start = pos_;
    int depth = 1;
    while (pos_ < end_ && depth > 0) {
      if (toks_[pos_].text == "(" || toks_[pos_].text == "[") {
        ++depth;
      } else if (toks_[pos_].text == ")" || toks_[pos_].text == "]") {
        --depth;
        if (depth == 0) {
          args.emplace_back(arg_start, pos_);
          ++pos_;
          break;
        }
      } else if (depth == 1 && toks_[pos_].text == ",") {
        args.emplace_back(arg_start, pos_);
        arg_start = pos_ + 1u;
      }
      ++pos_;
    }
    if (pos_ < end_ && toks_[pos_].text == ";") {
      ++pos_;
    }

    ParsedTimingCheck tc;
    tc.kind = *kind;
    auto arg = [&](size_t idx) -> std::pair<size_t, size_t> {
      return idx < args.size() ? args[idx] : std::pair<size_t, size_t>{0u, 0u};
    };

    switch (*kind) {
      case ir::TimingCheckKind::kSetup:
        // IEEE §31.3.1: `$setup(data_event, ref_event, limit [, notifier])`
        if (args.size() >= 3u) {
          tc.data_ev = ParseTimingEventSlice(arg(0).first, arg(0).second);
          tc.ref_ev = ParseTimingEventSlice(arg(1).first, arg(1).second);
          tc.limit1 = ParseTripletFromSlice(arg(2).first, arg(2).second);
          if (args.size() >= 4u) {
            tc.notifier = ExtractIdentFromSlice(arg(3).first, arg(3).second);
          }
        }
        break;
      case ir::TimingCheckKind::kHold:
      case ir::TimingCheckKind::kRecovery:
      case ir::TimingCheckKind::kRemoval:
      case ir::TimingCheckKind::kSkew:
        // `$hold/$recovery/$removal/$skew(ref_event, data_event, limit [, notifier])`
        if (args.size() >= 3u) {
          tc.ref_ev = ParseTimingEventSlice(arg(0).first, arg(0).second);
          tc.data_ev = ParseTimingEventSlice(arg(1).first, arg(1).second);
          tc.limit1 = ParseTripletFromSlice(arg(2).first, arg(2).second);
          if (args.size() >= 4u) {
            tc.notifier = ExtractIdentFromSlice(arg(3).first, arg(3).second);
          }
        }
        break;
      case ir::TimingCheckKind::kSetupHold:
      case ir::TimingCheckKind::kRecRem:
        // `$setuphold/$recrem(ref, data, lim1, lim2 [, notif [, ts_c [, tc_c [, d_ref [,
        // d_data]]]]])`
        if (args.size() >= 4u) {
          tc.ref_ev = ParseTimingEventSlice(arg(0).first, arg(0).second);
          tc.data_ev = ParseTimingEventSlice(arg(1).first, arg(1).second);
          tc.limit1 = ParseTripletFromSlice(arg(2).first, arg(2).second);
          tc.limit2 = ParseTripletFromSlice(arg(3).first, arg(3).second);
          if (args.size() >= 5u) {
            tc.notifier = ExtractIdentFromSlice(arg(4).first, arg(4).second);
          }
          if (args.size() >= 6u) {
            tc.timestamp_cond_tokens = ExtractTokensFromSlice(arg(5).first, arg(5).second);
          }
          if (args.size() >= 7u) {
            tc.timecheck_cond_tokens = ExtractTokensFromSlice(arg(6).first, arg(6).second);
          }
          if (args.size() >= 8u) {
            tc.delayed_ref = ExtractIdentFromSlice(arg(7).first, arg(7).second);
          }
          if (args.size() >= 9u) {
            tc.delayed_data = ExtractIdentFromSlice(arg(8).first, arg(8).second);
          }
        }
        break;
      case ir::TimingCheckKind::kWidth:
        // `$width(ref_event, limit [, threshold [, notifier]])`
        if (args.size() >= 2u) {
          tc.ref_ev = ParseTimingEventSlice(arg(0).first, arg(0).second);
          tc.limit1 = ParseTripletFromSlice(arg(1).first, arg(1).second);
          if (args.size() >= 3u) {
            tc.limit2 = ParseTripletFromSlice(arg(2).first, arg(2).second);
          }
          if (args.size() >= 4u) {
            tc.notifier = ExtractIdentFromSlice(arg(3).first, arg(3).second);
          }
        }
        break;
      case ir::TimingCheckKind::kPeriod:
        // `$period(ref_event, limit [, notifier])`
        if (args.size() >= 2u) {
          tc.ref_ev = ParseTimingEventSlice(arg(0).first, arg(0).second);
          tc.limit1 = ParseTripletFromSlice(arg(1).first, arg(1).second);
          if (args.size() >= 3u) {
            tc.notifier = ExtractIdentFromSlice(arg(2).first, arg(2).second);
          }
        }
        break;
      case ir::TimingCheckKind::kTimeSkew:
        // IEEE §31.4.4: `$timeskew(ref_event, data_event, limit [, notifier [, ev_flag [,
        // rem_flag]]])`
        if (args.size() >= 3u) {
          tc.ref_ev = ParseTimingEventSlice(arg(0).first, arg(0).second);
          tc.data_ev = ParseTimingEventSlice(arg(1).first, arg(1).second);
          tc.limit1 = ParseTripletFromSlice(arg(2).first, arg(2).second);
          if (args.size() >= 4u) {
            tc.notifier = ExtractIdentFromSlice(arg(3).first, arg(3).second);
          }
          if (args.size() >= 5u) {
            const auto fl = ParseTripletFromSlice(arg(4).first, arg(4).second);
            tc.event_based_flag = fl.HasAny() && fl.Select(ir::MtmCorner::kTyp) != 0.0;
          }
          if (args.size() >= 6u) {
            const auto fl = ParseTripletFromSlice(arg(5).first, arg(5).second);
            tc.remain_active_flag = fl.HasAny() && fl.Select(ir::MtmCorner::kTyp) != 0.0;
          }
        }
        break;
      case ir::TimingCheckKind::kFullSkew:
        // IEEE §31.4.5: `$fullskew(ref_ev, data_ev, lim1, lim2 [, notif [, ev_flag [, rem_flag]]])`
        if (args.size() >= 4u) {
          tc.ref_ev = ParseTimingEventSlice(arg(0).first, arg(0).second);
          tc.data_ev = ParseTimingEventSlice(arg(1).first, arg(1).second);
          tc.limit1 = ParseTripletFromSlice(arg(2).first, arg(2).second);
          tc.limit2 = ParseTripletFromSlice(arg(3).first, arg(3).second);
          if (args.size() >= 5u) {
            tc.notifier = ExtractIdentFromSlice(arg(4).first, arg(4).second);
          }
          if (args.size() >= 6u) {
            const auto fl = ParseTripletFromSlice(arg(5).first, arg(5).second);
            tc.event_based_flag = fl.HasAny() && fl.Select(ir::MtmCorner::kTyp) != 0.0;
          }
          if (args.size() >= 7u) {
            const auto fl = ParseTripletFromSlice(arg(6).first, arg(6).second);
            tc.remain_active_flag = fl.HasAny() && fl.Select(ir::MtmCorner::kTyp) != 0.0;
          }
        }
        break;
      case ir::TimingCheckKind::kNoChange:
        // `$nochange(ref_event, data_event, start_offset, end_offset [, notifier])`
        if (args.size() >= 4u) {
          tc.ref_ev = ParseTimingEventSlice(arg(0).first, arg(0).second);
          tc.data_ev = ParseTimingEventSlice(arg(1).first, arg(1).second);
          tc.limit1 = ParseTripletFromSlice(arg(2).first, arg(2).second);
          tc.limit2 = ParseTripletFromSlice(arg(3).first, arg(3).second);
          if (args.size() >= 5u) {
            tc.notifier = ExtractIdentFromSlice(arg(4).first, arg(4).second);
          }
        }
        break;
    }

    if (!tc.ref_ev.port.empty()) {
      out_.timing_checks.push_back(std::move(tc));
    }
  }

  std::span<const lang::Token> toks_;
  size_t pos_ = 0;
  size_t end_ = 0;
  ParsedModuleSpecify& out_;
};

}  // namespace

std::optional<ir::TimingConditionIR> BindConditionTokens(const std::vector<std::string>& toks,
                                                         const ScopeContext& ctx);
std::string JoinCondTokens(const std::vector<std::string>& toks);

void ExtractUdpDefsFromTokens(const lang::SourceManager& sources,
                              std::span<const lang::Token> tokens, ir::SimDesign& design);

void Lowerer::LowerGlsSpecifyAndUdps(std::span<const lang::Token> tokens) {
  if (tokens.empty()) {
    return;
  }

  // 1. Scan preprocessed tokens for `primitive ... endprimitive` UDP defs and `specify` blocks.
  std::unordered_map<std::string, ParsedModuleSpecify> mod_specifies;
  std::vector<std::string> mod_stack;

  for (size_t i = 0; i < tokens.size();) {
    const std::string& txt = tokens[i].text;
    if ((txt == "module" || txt == "macromodule") && i + 1u < tokens.size()) {
      size_t name_i = i + 1u;
      if (tokens[name_i].text == "static" || tokens[name_i].text == "automatic") {
        ++name_i;
      }
      if (name_i < tokens.size() && tokens[name_i].kind == lang::TokenKind::kIdent) {
        mod_stack.push_back(tokens[name_i].text);
      }
      i = name_i + 1u;
      continue;
    }
    if (txt == "endmodule") {
      if (!mod_stack.empty()) {
        mod_stack.pop_back();
      }
      ++i;
      continue;
    }
    if (txt == "specify" && !mod_stack.empty()) {
      const size_t spec_start = i + 1u;
      size_t j = spec_start;
      while (j < tokens.size() && tokens[j].text != "endspecify") {
        ++j;
      }
      SpecifyTokenParser sp(tokens, spec_start, j, mod_specifies[mod_stack.back()]);
      sp.ParseBlock();
      i = (j < tokens.size()) ? (j + 1u) : j;
      continue;
    }
    ++i;
  }

  ExtractUdpDefsFromTokens(sources_, tokens, design_);

  // 3. Instantiate parsed `specify` paths and timing checks for every matching elaborated scope.
  for (const ScopeContext& ctx : scopes_) {
    const ir::SimScope& sc = design_.scopes[ctx.scope_id.Index()];
    const auto mit = mod_specifies.find(sc.module_name);
    if (mit == mod_specifies.end()) {
      continue;
    }
    const ParsedModuleSpecify& ps = mit->second;
    const int32_t scope_unit =
        sc.has_timescale ? sc.timescale.unit_exp : design_.timescale.unit_exp;
    const int32_t exp_diff = scope_unit - design_.timescale.precision_exp;
    const double scale = std::pow(10.0, static_cast<double>(exp_diff));

    auto lookup_sig = [&](const std::string& name) -> SignalId {
      if (name.empty()) {
        return SignalId::Invalid();
      }
      if (const auto ait = ctx.inout_aliases.find(name);
          ait != ctx.inout_aliases.end() && !ait->second.empty()) {
        return ait->second[0].phys_sig;
      }
      if (const auto it = ctx.signals.find(name); it != ctx.signals.end()) {
        return it->second;
      }
      return SignalId::Invalid();
    };

    for (const ParsedSpecifyPath& pp : ps.paths) {
      const auto cond_ir = BindConditionTokens(pp.cond_tokens, ctx);
      const std::string cond_str = JoinCondTokens(pp.cond_tokens);
      const size_t n_src = pp.src_ports.size();
      const size_t n_dst = pp.dst_ports.size();

      auto emit_path = [&](const std::string& sp_name, const std::string& dp_name) {
        ir::SpecifyPathIR sp;
        sp.scope = ctx.scope_id;
        sp.scope_path = sc.full_path;
        sp.module_name = sc.module_name;
        sp.src_port = sp_name;
        sp.dst_port = dp_name;
        sp.src_sig = lookup_sig(sp_name);
        sp.dst_sig = lookup_sig(dp_name);
        sp.src_edge = pp.src_edge;
        sp.is_full_connection = pp.is_full;
        sp.is_edge_sensitive = pp.is_edge_sensitive;
        sp.is_ifnone = pp.is_ifnone;
        sp.cond = cond_ir;
        sp.cond_text = cond_str;
        sp.delays = pp.delays;
        sp.unit_to_precision_scale = scale;

        const std::string pair_key = fmt::format("{}${}", sp_name, dp_name);
        if (const auto pit = ps.pair_pathpulse.find(pair_key); pit != ps.pair_pathpulse.end()) {
          sp.has_pathpulse = true;
          sp.pulse_reject = pit->second.first;
          sp.pulse_error = pit->second.second;
        } else if (ps.default_pathpulse.has_value()) {
          sp.has_pathpulse = true;
          sp.pulse_reject = ps.default_pathpulse->first;
          sp.pulse_error = ps.default_pathpulse->second;
        }
        if (const auto stit = ps.pulse_styles.find(dp_name); stit != ps.pulse_styles.end()) {
          sp.pulse_style = stit->second;
        }
        if (sp.dst_sig.IsValid()) {
          design_.gls.specify_paths.push_back(std::move(sp));
        }
      };

      if (pp.is_full || n_src != n_dst) {
        for (const std::string& sp_name : pp.src_ports) {
          for (const std::string& dp_name : pp.dst_ports) {
            emit_path(sp_name, dp_name);
          }
        }
      } else {
        for (size_t k = 0; k < n_src; ++k) {
          emit_path(pp.src_ports[k], pp.dst_ports[k]);
        }
      }
    }

    for (const ParsedTimingCheck& ptc : ps.timing_checks) {
      ir::TimingCheckIR tc;
      tc.scope = ctx.scope_id;
      tc.scope_path = sc.full_path;
      tc.module_name = sc.module_name;
      tc.kind = ptc.kind;
      tc.ref_port = ptc.ref_ev.port;
      tc.data_port = ptc.data_ev.port;
      tc.ref_sig = lookup_sig(ptc.ref_ev.port);
      tc.data_sig = lookup_sig(ptc.data_ev.port);
      tc.ref_edge = ptc.ref_ev.edge;
      tc.data_edge = ptc.data_ev.edge;
      tc.ref_cond = BindConditionTokens(ptc.ref_ev.cond_tokens, ctx);
      tc.data_cond = BindConditionTokens(ptc.data_ev.cond_tokens, ctx);
      tc.timestamp_cond = BindConditionTokens(ptc.timestamp_cond_tokens, ctx);
      tc.timecheck_cond = BindConditionTokens(ptc.timecheck_cond_tokens, ctx);
      tc.limit1 = ptc.limit1;
      tc.limit2 = ptc.limit2;
      tc.unit_to_precision_scale = scale;
      tc.notifier_name = ptc.notifier;
      tc.notifier_sig = lookup_sig(ptc.notifier);
      tc.delayed_ref_name = ptc.delayed_ref;
      tc.delayed_data_name = ptc.delayed_data;
      tc.delayed_ref_sig = lookup_sig(ptc.delayed_ref);
      tc.delayed_data_sig = lookup_sig(ptc.delayed_data);
      tc.event_based_flag = ptc.event_based_flag;
      tc.remain_active_flag = ptc.remain_active_flag;
      if (tc.ref_sig.IsValid()) {
        design_.gls.timing_checks.push_back(std::move(tc));
      }
    }
  }
}

}  // namespace svpp::frontend::detail
