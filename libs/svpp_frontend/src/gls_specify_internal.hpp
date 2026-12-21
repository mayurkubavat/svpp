/**
 * @file gls_specify_internal.hpp
 * @brief Internal parsed `specify`-block structures shared between token parsing and IR lowering.
 */
#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/ir/gls_timing.hpp"

namespace svpp::frontend::detail {

/// Parsed IEEE 1800-2023 §30.4 module path declaration inside a `specify` block.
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

/// Parsed timing-check reference or data event (`posedge clk &&& en`).
struct ParsedTimingEvent {
  std::string port;
  ir::GlsEdgeKind edge = ir::GlsEdgeKind::kAny;
  std::vector<std::string> cond_tokens;
};

/// Parsed IEEE 1800-2023 §31 system timing check (`$setup`, `$hold`, `$width`, etc.).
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

/// Aggregated `specparam`, path, and timing-check records parsed from a module's `specify` block.
struct ParsedModuleSpecify {
  std::unordered_map<std::string, ir::DelayTriplet> specparams;
  std::optional<std::pair<ir::DelayTriplet, ir::DelayTriplet>> default_pathpulse;
  std::unordered_map<std::string, std::pair<ir::DelayTriplet, ir::DelayTriplet>> pair_pathpulse;
  std::unordered_map<std::string, ir::PulseStyle> pulse_styles;
  std::vector<ParsedSpecifyPath> paths;
  std::vector<ParsedTimingCheck> timing_checks;
};

/// Parses a single `specify ... endspecify` token slice `[start, end)` into `out`.
void ParseSpecifyTokenBlock(std::span<const lang::Token> tokens, size_t start, size_t end,
                            ParsedModuleSpecify& out);

}  // namespace svpp::frontend::detail
