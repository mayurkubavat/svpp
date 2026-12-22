// =============================================================================
// debug_control.cpp — Breakpoint/Watchpoint Controller & Plusarg Matchers
// =============================================================================

/// @file debug_control.cpp
/// @brief Implements `svpp::sim::DebugController` (line, time, and signal
///        watchpoints) and IEEE 1800-2023 §21.6 plusarg matchers
///        (`MatchTestPlusarg`, `MatchValuePlusarg`).

#include "svpp/sim/debug_control.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <utility>

#include "kernel_internal.hpp"

namespace svpp::sim {

namespace {

std::string FileBasename(std::string_view p) {
  const size_t slash = p.find_last_of("/\\");
  return (slash == std::string_view::npos) ? std::string(p) : std::string(p.substr(slash + 1u));
}

bool FilePathMatches(std::string_view bp_file, std::string_view design_file) noexcept {
  if (bp_file == design_file) {
    return true;
  }
  if (bp_file.empty() || design_file.empty()) {
    return false;
  }
  const std::string b1 = FileBasename(bp_file);
  const std::string b2 = FileBasename(design_file);
  return b1 == b2;
}

std::string FormatSourceLoc(const ir::SimDesign& design, SourceLoc loc) {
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

}  // namespace

std::string_view BreakpointKindName(BreakpointKind kind) noexcept {
  switch (kind) {
    case BreakpointKind::kLine:
      return "line";
    case BreakpointKind::kTime:
      return "time";
    case BreakpointKind::kWatch:
      return "watch";
  }
  return "line";
}

std::string_view StopReasonName(StopReason reason) noexcept {
  switch (reason) {
    case StopReason::kNone:
      return "none";
    case StopReason::kFinished:
      return "finished";
    case StopReason::kStopped:
      return "stopped";
    case StopReason::kDebugStop:
      return "debug_stop";
    case StopReason::kEventExhausted:
      return "event_exhausted";
    case StopReason::kTimeLimit:
      return "time_limit";
    case StopReason::kExternalStop:
      return "external_stop";
    case StopReason::kStepComplete:
      return "step_complete";
    case StopReason::kBreakpointLine:
      return "breakpoint_line";
    case StopReason::kBreakpointTime:
      return "breakpoint_time";
    case StopReason::kWatchpoint:
      return "watchpoint";
  }
  return "none";
}

uint32_t DebugController::AddLineBreakpoint(std::string file, uint32_t line) {
  return AddConditionalLineBreakpoint(std::move(file), line, {});
}

uint32_t DebugController::AddConditionalLineBreakpoint(
    std::string file, uint32_t line, std::function<bool(const StateBuffer&)> predicate) {
  const uint32_t id = next_id_++;
  breakpoints_.push_back(BreakpointInfo{
      .id = id,
      .kind = BreakpointKind::kLine,
      .enabled = true,
      .hit_count = 0,
      .file = std::move(file),
      .line = line,
      .custom_line_pred = std::move(predicate),
  });
  return id;
}

uint32_t DebugController::AddTimeBreakpoint(uint64_t time) {
  const uint32_t id = next_id_++;
  breakpoints_.push_back(BreakpointInfo{
      .id = id,
      .kind = BreakpointKind::kTime,
      .enabled = true,
      .hit_count = 0,
      .target_time = time,
  });
  return id;
}

Result<uint32_t> DebugController::AddWatchpoint(const ir::SimDesign& design,
                                                std::string_view signal_path,
                                                std::optional<Logic4> match_value) {
  const WatchPredicateKind pred =
      match_value.has_value() ? WatchPredicateKind::kEqual : WatchPredicateKind::kAnyChange;
  return AddConditionalWatchpoint(design, signal_path, pred, std::move(match_value));
}

Result<uint32_t> DebugController::AddConditionalWatchpoint(
    const ir::SimDesign& design, std::string_view signal_path, WatchPredicateKind predicate,
    std::optional<Logic4> target_value,
    std::function<bool(const Logic4&, const StateBuffer&)> custom_pred) {
  const auto sid = design.FindSignal(signal_path);
  if (!sid.has_value()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound,
                                       fmt::format("unknown watchpoint signal '{}'", signal_path)));
  }
  if (!design.IsSignalDebugAllowed(*sid)) {
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime, "watchpoint denied by IEEE 1735 IP protection debug rights"));
  }
  const ir::SimSignal& meta = design.signals[sid->Index()];
  std::optional<Logic4> sized_match;
  if (target_value.has_value()) {
    sized_match = target_value->Resize(meta.width, meta.is_signed);
  }
  const uint32_t id = next_id_++;
  breakpoints_.push_back(BreakpointInfo{
      .id = id,
      .kind = BreakpointKind::kWatch,
      .enabled = true,
      .hit_count = 0,
      .signal = *sid,
      .signal_path = meta.full_path,
      .match_value = std::move(sized_match),
      .watch_pred = predicate,
      .custom_watch_pred = std::move(custom_pred),
  });
  return id;
}

bool DebugController::SetEnabled(uint32_t id, bool enabled) noexcept {
  for (BreakpointInfo& bp : breakpoints_) {
    if (bp.id == id) {
      bp.enabled = enabled;
      return true;
    }
  }
  return false;
}

bool DebugController::Remove(uint32_t id) noexcept {
  const auto it =
      std::ranges::find_if(breakpoints_, [id](const BreakpointInfo& b) { return b.id == id; });
  if (it == breakpoints_.end()) {
    return false;
  }
  breakpoints_.erase(it);
  return true;
}

void DebugController::Clear() noexcept {
  breakpoints_.clear();
  last_fired_time_bp_time_.reset();
}

bool DebugController::HasActiveBreakpoints() const noexcept {
  return std::ranges::any_of(breakpoints_, [](const BreakpointInfo& b) { return b.enabled; });
}

std::optional<StopEvent> DebugController::CheckLineHit(const ir::SimDesign& design, SourceLoc loc,
                                                       uint64_t time, uint32_t delta,
                                                       const StateBuffer* state) {
  const uint32_t eff_file = loc.HasExpansion() ? loc.expansion_file : loc.file;
  const uint32_t eff_line = loc.HasExpansion() ? loc.expansion_line : loc.line;
  if (!loc.IsKnown() || eff_file == 0u || (eff_file - 1u) >= design.files.size()) {
    return std::nullopt;
  }
  if (design.files[eff_file - 1u].ip_protected) {
    return std::nullopt;
  }
  const std::string_view src_file = design.files[eff_file - 1u].path;
  for (BreakpointInfo& bp : breakpoints_) {
    if (!bp.enabled || bp.kind != BreakpointKind::kLine) {
      continue;
    }
    if (bp.line == eff_line && FilePathMatches(bp.file, src_file)) {
      if (bp.custom_line_pred && (state == nullptr || !bp.custom_line_pred(*state))) {
        continue;
      }
      ++bp.hit_count;
      const std::string loc_str = FormatSourceLoc(design, loc);
      return StopEvent{
          .reason = StopReason::kBreakpointLine,
          .breakpoint_id = bp.id,
          .time = time,
          .delta = delta,
          .location = loc_str,
          .detail = fmt::format("hit line breakpoint #{} at {}", bp.id, loc_str),
      };
    }
  }
  return std::nullopt;
}

std::optional<StopEvent> DebugController::CheckWatchHit(SignalId sig, const Logic4& new_val,
                                                        uint64_t time, uint32_t delta,
                                                        const StateBuffer* state) {
  for (BreakpointInfo& bp : breakpoints_) {
    if (!bp.enabled || bp.kind != BreakpointKind::kWatch || bp.signal != sig) {
      continue;
    }
    bool matched = true;
    switch (bp.watch_pred) {
      case WatchPredicateKind::kAnyChange:
        if (bp.match_value.has_value()) {
          matched = detail::EvalCaseEq(new_val, *bp.match_value, false).IsTrue();
        }
        break;
      case WatchPredicateKind::kEqual:
        matched = !bp.match_value.has_value() ||
                  detail::EvalCaseEq(new_val, *bp.match_value, false).IsTrue();
        break;
      case WatchPredicateKind::kNotEqual:
        matched = bp.match_value.has_value() &&
                  !detail::EvalCaseEq(new_val, *bp.match_value, false).IsTrue();
        break;
      case WatchPredicateKind::kGreaterThan:
        if (bp.match_value.has_value()) {
          const auto cmp = detail::CompareLogic4(new_val, *bp.match_value, new_val.IsSigned());
          matched = cmp.has_value() && *cmp > 0;
        } else {
          matched = false;
        }
        break;
      case WatchPredicateKind::kLessThan:
        if (bp.match_value.has_value()) {
          const auto cmp = detail::CompareLogic4(new_val, *bp.match_value, new_val.IsSigned());
          matched = cmp.has_value() && *cmp < 0;
        } else {
          matched = false;
        }
        break;
      case WatchPredicateKind::kHasX:
        matched = new_val.HasX();
        break;
      case WatchPredicateKind::kHasZ:
        matched = new_val.HasZ();
        break;
      case WatchPredicateKind::kCustom:
        matched = bp.custom_watch_pred && state != nullptr && bp.custom_watch_pred(new_val, *state);
        break;
    }
    if (!matched) {
      continue;
    }
    ++bp.hit_count;
    const std::string vs = new_val.FormatCompactSv();
    return StopEvent{
        .reason = StopReason::kWatchpoint,
        .breakpoint_id = bp.id,
        .time = time,
        .delta = delta,
        .signal_path = bp.signal_path,
        .detail =
            fmt::format("hit watchpoint #{} on {} = {} at t={}", bp.id, bp.signal_path, vs, time),
    };
  }
  return std::nullopt;
}

std::optional<uint64_t> DebugController::NextTimeBreakpoint(uint64_t after_time) const noexcept {
  std::optional<uint64_t> earliest;
  for (const BreakpointInfo& bp : breakpoints_) {
    if (!bp.enabled || bp.kind != BreakpointKind::kTime) {
      continue;
    }
    if (bp.target_time > after_time) {
      if (!earliest.has_value() || bp.target_time < *earliest) {
        earliest = bp.target_time;
      }
    }
  }
  return earliest;
}

std::optional<StopEvent> DebugController::CheckTimeHit(uint64_t cur_time, uint32_t delta) {
  if (last_fired_time_bp_time_.has_value() && *last_fired_time_bp_time_ == cur_time) {
    return std::nullopt;
  }
  for (BreakpointInfo& bp : breakpoints_) {
    if (!bp.enabled || bp.kind != BreakpointKind::kTime) {
      continue;
    }
    if (bp.target_time == cur_time) {
      ++bp.hit_count;
      last_fired_time_bp_time_ = cur_time;
      return StopEvent{
          .reason = StopReason::kBreakpointTime,
          .breakpoint_id = bp.id,
          .time = cur_time,
          .delta = delta,
          .detail = fmt::format("hit time breakpoint #{} at @{}", bp.id, cur_time),
      };
    }
  }
  return std::nullopt;
}

bool MatchTestPlusarg(const std::vector<std::string>& plusargs, std::string_view prefix) noexcept {
  if (prefix.empty()) {
    return !plusargs.empty();
  }
  for (const std::string& arg : plusargs) {
    if (arg.starts_with(prefix)) {
      return true;
    }
  }
  return false;
}

std::optional<ParsedPlusargValue> MatchValuePlusarg(const std::vector<std::string>& plusargs,
                                                    std::string_view fmt_str, uint32_t dest_width,
                                                    bool dest_signed) {
  const size_t pct = fmt_str.find('%');
  if (pct == std::string_view::npos || pct + 1u >= fmt_str.size()) {
    return std::nullopt;
  }
  const std::string_view prefix = fmt_str.substr(0, pct);
  size_t spec_idx = pct + 1u;
  while (spec_idx < fmt_str.size() &&
         std::isdigit(static_cast<unsigned char>(fmt_str[spec_idx])) != 0) {
    ++spec_idx;
  }
  if (spec_idx >= fmt_str.size()) {
    return std::nullopt;
  }
  const char spec = static_cast<char>(std::tolower(static_cast<unsigned char>(fmt_str[spec_idx])));
  const std::string_view suffix = fmt_str.substr(spec_idx + 1u);
  const uint32_t w = std::max<uint32_t>(1u, dest_width);

  auto is_valid_hex = [](char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return std::isxdigit(u) != 0 || c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?';
  };
  auto is_valid_bin = [](char c) noexcept {
    return c == '0' || c == '1' || c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?';
  };
  auto is_valid_oct = [](char c) noexcept {
    return (c >= '0' && c <= '7') || c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?';
  };

  for (const std::string& arg : plusargs) {
    if (!arg.starts_with(prefix)) {
      continue;
    }
    std::string_view val_sv = std::string_view(arg).substr(prefix.size());
    if (!suffix.empty()) {
      if (!val_sv.ends_with(suffix)) {
        continue;
      }
      val_sv.remove_suffix(suffix.size());
    }
    if (spec == 's') {
      return ParsedPlusargValue{
          .is_string = true,
          .bits = Logic4::Zero(w, dest_signed),
          .str = std::string(val_sv),
      };
    }
    // Strip underscores allowed in SV numeric plusargs (e.g. +ADDR=dead_beef).
    std::string cleaned;
    cleaned.reserve(val_sv.size());
    for (char c : val_sv) {
      if (c != '_') {
        cleaned.push_back(c);
      }
    }
    if (cleaned.empty() || std::isspace(static_cast<unsigned char>(cleaned.front())) != 0) {
      continue;
    }
    char* end = nullptr;
    if (spec == 'f' || spec == 'g' || spec == 'e') {
      const double dv = std::strtod(cleaned.c_str(), &end);
      if (end == cleaned.c_str() || *end != '\0') {
        continue;
      }
      return ParsedPlusargValue{
          .is_string = false,
          .is_real = true,
          .real_val = dv,
          .bits = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false),
      };
    }
    if (spec == 'd') {
      if (cleaned == "x" || cleaned == "X") {
        return ParsedPlusargValue{.is_string = false, .bits = Logic4::AllX(w, dest_signed)};
      }
      if (cleaned == "z" || cleaned == "Z" || cleaned == "?") {
        return ParsedPlusargValue{.is_string = false, .bits = Logic4::AllZ(w, dest_signed)};
      }
      const long long v = std::strtoll(cleaned.c_str(), &end, 10);
      if (end == cleaned.c_str() || *end != '\0') {
        continue;
      }
      return ParsedPlusargValue{
          .is_string = false,
          .bits = Logic4::FromI64(w, static_cast<int64_t>(v), dest_signed),
      };
    }
    if (spec == 'u') {
      if (cleaned.front() == '-') {
        continue;
      }
      const unsigned long long v = std::strtoull(cleaned.c_str(), &end, 10);
      if (end == cleaned.c_str() || *end != '\0') {
        continue;
      }
      return ParsedPlusargValue{
          .is_string = false,
          .bits = Logic4::FromU64(w, static_cast<uint64_t>(v), dest_signed),
      };
    }
    if (spec == 'h' || spec == 'x') {
      std::string_view hex = cleaned;
      if (hex.starts_with("0x") || hex.starts_with("0X")) {
        hex = hex.substr(2);
      }
      if (hex.empty() || !std::ranges::all_of(hex, is_valid_hex)) {
        continue;
      }
      const std::string sv_lit = fmt::format("{}'h{}", w, hex);
      if (auto lv = Logic4::ParseSvLiteral(sv_lit); lv.has_value()) {
        return ParsedPlusargValue{.is_string = false, .bits = lv->Resize(w, dest_signed)};
      }
      continue;
    }
    if (spec == 'b') {
      if (!std::ranges::all_of(cleaned, is_valid_bin)) {
        continue;
      }
      const std::string sv_lit = fmt::format("{}'b{}", w, cleaned);
      if (auto lv = Logic4::ParseSvLiteral(sv_lit); lv.has_value()) {
        return ParsedPlusargValue{.is_string = false, .bits = lv->Resize(w, dest_signed)};
      }
      continue;
    }
    if (spec == 'o') {
      if (!std::ranges::all_of(cleaned, is_valid_oct)) {
        continue;
      }
      const std::string sv_lit = fmt::format("{}'o{}", w, cleaned);
      if (auto lv = Logic4::ParseSvLiteral(sv_lit); lv.has_value()) {
        return ParsedPlusargValue{.is_string = false, .bits = lv->Resize(w, dest_signed)};
      }
      continue;
    }
    return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace svpp::sim
