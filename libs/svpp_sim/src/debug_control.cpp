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
  const uint32_t w = std::max<uint32_t>(1u, dest_width);

  for (const std::string& arg : plusargs) {
    if (!arg.starts_with(prefix)) {
      continue;
    }
    const std::string_view val_sv = std::string_view(arg).substr(prefix.size());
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
    if (cleaned.empty()) {
      return std::nullopt;
    }
    char* end = nullptr;
    if (spec == 'f' || spec == 'g' || spec == 'e') {
      const double dv = std::strtod(cleaned.c_str(), &end);
      if (end == cleaned.c_str()) {
        return std::nullopt;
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
      if (end == cleaned.c_str()) {
        return std::nullopt;
      }
      return ParsedPlusargValue{
          .is_string = false,
          .bits = Logic4::FromI64(w, static_cast<int64_t>(v), dest_signed),
      };
    }
    if (spec == 'u') {
      const unsigned long long v = std::strtoull(cleaned.c_str(), &end, 10);
      if (end == cleaned.c_str()) {
        return std::nullopt;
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
      const std::string sv_lit = fmt::format("{}'h{}", w, hex);
      if (auto lv = Logic4::ParseSvLiteral(sv_lit); lv.has_value()) {
        return ParsedPlusargValue{.is_string = false, .bits = lv->Resize(w, dest_signed)};
      }
      return std::nullopt;
    }
    if (spec == 'b') {
      const std::string sv_lit = fmt::format("{}'b{}", w, cleaned);
      if (auto lv = Logic4::ParseSvLiteral(sv_lit); lv.has_value()) {
        return ParsedPlusargValue{.is_string = false, .bits = lv->Resize(w, dest_signed)};
      }
      return std::nullopt;
    }
    if (spec == 'o') {
      const std::string sv_lit = fmt::format("{}'o{}", w, cleaned);
      if (auto lv = Logic4::ParseSvLiteral(sv_lit); lv.has_value()) {
        return ParsedPlusargValue{.is_string = false, .bits = lv->Resize(w, dest_signed)};
      }
      return std::nullopt;
    }
  }
  return std::nullopt;
}

// =============================================================================
// Kernel Debug, Force/Release/Deposit, Stepping & Plusarg Methods
// =============================================================================

Status Kernel::Impl::ApplyForce(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                const Logic4& val, ProcessId driver) {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  const auto prev = state.ReadEffective(sig);
  const ir::SimSignal& meta = design.signals[sig.Index()];
  Logic4 sized = val.Resize(meta.width, meta.is_signed);
  if (!meta.four_state) {
    sized = sized.ToTwoState();
  }
  SVPP_ASSIGN_OR_RETURN(const bool changed, state.Force(sig, sized));
  if (changed && prev.has_value()) {
    if (const auto cur = state.ReadEffective(sig); cur.has_value()) {
      OnSignalChanged(sig, *prev, *cur, driver);
    }
  }
  return OkStatus();
}

Status Kernel::Impl::ApplyRelease(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                  ProcessId driver) {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  const auto prev = state.ReadEffective(sig);
  SVPP_ASSIGN_OR_RETURN(const bool changed, state.Release(sig));

  // IEEE 1800-2023 §10.6.2: on release, re-evaluate continuous drivers (assign / gate / comb)
  // and multi-driver nets so the released signal immediately reflects its active drivers.
  const ir::SimSignal& meta = design.signals[sig.Index()];
  if (meta.backing_net.IsValid() && meta.backing_net.Index() < design.nets.size()) {
    const ir::SimNet& net = design.nets[meta.backing_net.Index()];
    const auto& drv_vals = net_drivers[meta.backing_net.Index()];
    Logic4 resolved;
    if (net.resolution_fn.has_value()) {
      const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
      resolved = ResolveUserNettype(design, state, net, drv_vals, cur_now);
    } else if (net.is_real && !drv_vals.empty()) {
      resolved = drv_vals.back().Resize(net.width, false);
    } else {
      std::vector<Logic4> full_drivers;
      full_drivers.reserve(net.drivers.size());
      for (size_t i = 0; i < net.drivers.size(); ++i) {
        const ir::NetDriverSlot& ds = net.drivers[i];
        if (ds.bit_lsb == 0u && ds.width == net.width) {
          full_drivers.push_back(drv_vals[i]);
        } else {
          Logic4 padded = Logic4::AllZ(net.width, false);
          const Logic4& dv = drv_vals[i];
          for (uint32_t b = 0; b < ds.width && (ds.bit_lsb + b) < net.width; ++b) {
            padded.SetBit(ds.bit_lsb + b, dv.Bit(b));
          }
          full_drivers.push_back(std::move(padded));
        }
      }
      resolved = Logic4::ResolveTri(full_drivers, net.width, net.kind);
    }
    const auto dep_st = state.Deposit(sig, resolved);
    (void)dep_st;
  }

  if (sig.Index() < continuous_writers.size()) {
    for (ProcessId cpid : continuous_writers[sig.Index()]) {
      EnqueueActive(cpid);
    }
  }
  ReapplyProcAssignOnRelease(design, state, sig,
                             owner_kernel_ != nullptr ? owner_kernel_->now_ : 0u);

  if (prev.has_value()) {
    if (const auto cur = state.ReadEffective(sig); cur.has_value()) {
      if (changed || !detail::EvalCaseEq(*prev, *cur, false).IsTrue()) {
        OnSignalChanged(sig, *prev, *cur, driver);
      }
    }
  }
  return OkStatus();
}

Status Kernel::Impl::ApplySvForce(const ir::SimDesign& design, StateBuffer& state,
                                  const ir::ForceReleaseIrStmt& node,
                                  const std::vector<Logic4>& locals, uint64_t now,
                                  ProcessId driver) {
  const SignalId sig = node.signal;
  if (!sig.IsValid() || sig.Index() >= design.signals.size() || node.rhs == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid force target"));
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  uint32_t slice_lsb = 0u;
  uint32_t slice_w = 0u;  // 0 == full signal
  if (node.slice.has_value()) {
    int64_t lsb = node.slice->const_lsb;
    if (node.slice->lsb_expr != nullptr) {
      const EvalVal iv = EvalExpr(design, state, *node.slice->lsb_expr, locals, now, 0);
      if (!iv.logic.IsKnown()) {
        return OkStatus();
      }
      lsb = static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
    }
    if (lsb < 0 || std::cmp_greater_equal(lsb, meta.width)) {
      return OkStatus();
    }
    slice_lsb = static_cast<uint32_t>(lsb);
    slice_w = node.slice->width;
  }

  const uint32_t target_w = (slice_w > 0u) ? slice_w : meta.width;
  const EvalVal v = EvalExpr(design, state, *node.rhs, locals, now, 0, target_w);

  // Remove any previously registered dynamic force entries for `sig` covered by this new force.
  if (const auto it = active_dynamic_forces.find(sig.raw); it != active_dynamic_forces.end()) {
    auto& entries = it->second;
    std::erase_if(entries, [&](const ActiveForceEntry& e) {
      if (slice_w == 0u) {
        return true;
      }
      if (e.width == 0u) {
        return false;
      }
      return e.lsb >= slice_lsb && (e.lsb + e.width) <= (slice_lsb + slice_w);
    });
    if (entries.empty()) {
      active_dynamic_forces.erase(it);
    }
  }

  // Register dynamic RHS tracking (IEEE 1800-2023 §10.6.2) when RHS depends on signals.
  if (!node.rhs_reads.empty()) {
    if (force_fanout.size() < design.signals.size()) {
      force_fanout.resize(design.signals.size());
    }
    active_dynamic_forces[sig.raw].push_back(ActiveForceEntry{
        .lsb = slice_lsb,
        .width = slice_w,
        .rhs = node.rhs.get(),
        .locals_snapshot = locals,
        .rhs_reads = node.rhs_reads,
    });
    for (SignalId dep : node.rhs_reads) {
      if (dep.IsValid() && dep.Index() < force_fanout.size()) {
        auto& fans = force_fanout[dep.Index()];
        if (std::ranges::find(fans, sig) == fans.end()) {
          fans.push_back(sig);
        }
      }
    }
  }

  const auto prev = state.ReadEffective(sig);
  bool changed = false;
  if (slice_w == 0u) {
    Logic4 sized = ResizeForAssign(v.logic, meta.width, meta.is_signed);
    if (!meta.four_state) {
      sized = sized.ToTwoState();
    }
    SVPP_ASSIGN_OR_RETURN(changed, state.Force(sig, sized));
  } else {
    SVPP_ASSIGN_OR_RETURN(changed, state.ForceSlice(sig, slice_lsb, slice_w, v.logic));
  }
  if (changed && prev.has_value()) {
    if (const auto cur = state.ReadEffective(sig); cur.has_value()) {
      OnSignalChanged(sig, *prev, *cur, driver);
    }
  }
  return OkStatus();
}

Status Kernel::Impl::ApplySvRelease(const ir::SimDesign& design, StateBuffer& state,
                                    const ir::ForceReleaseIrStmt& node,
                                    const std::vector<Logic4>& locals, uint64_t now,
                                    ProcessId driver) {
  const SignalId sig = node.signal;
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid release target"));
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  uint32_t slice_lsb = 0u;
  uint32_t slice_w = 0u;  // 0 == full signal
  if (node.slice.has_value()) {
    int64_t lsb = node.slice->const_lsb;
    if (node.slice->lsb_expr != nullptr) {
      const EvalVal iv = EvalExpr(design, state, *node.slice->lsb_expr, locals, now, 0);
      if (!iv.logic.IsKnown()) {
        return OkStatus();
      }
      lsb = static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
    }
    if (lsb < 0 || std::cmp_greater_equal(lsb, meta.width)) {
      return OkStatus();
    }
    slice_lsb = static_cast<uint32_t>(lsb);
    slice_w = node.slice->width;
  }

  // Clear matching dynamic force entries for `sig`.
  if (const auto it = active_dynamic_forces.find(sig.raw); it != active_dynamic_forces.end()) {
    auto& entries = it->second;
    std::erase_if(entries, [&](const ActiveForceEntry& e) {
      if (slice_w == 0u) {
        return true;
      }
      if (e.width == 0u) {
        return false;
      }
      return e.lsb >= slice_lsb && (e.lsb + e.width) <= (slice_lsb + slice_w);
    });
    if (entries.empty()) {
      active_dynamic_forces.erase(it);
    }
  }

  // IEEE 1800-2023 §10.6.2 net vs. variable release semantics:
  //   - Active procedural `assign` on variable: re-establish procedural `assign` immediately.
  //   - Net (`wire`/etc.) or continuous `assign` / gate primitive driver: immediately re-evaluate
  //     and restore the continuous driver's value.
  //   - Variable with NO active procedural `assign` and NO continuous driver: HOLD the forced
  //     value until the next procedural assignment writes to the variable.
  const bool has_proc_assign = proc_assigns.contains(sig.raw);
  bool has_cont_driver = false;
  if (sig.Index() < continuous_writers.size()) {
    for (ProcessId cpid : continuous_writers[sig.Index()]) {
      if (cpid.Index() < design.processes.size()) {
        const ir::SimProcessKind pk = design.processes[cpid.Index()].kind;
        if (pk == ir::SimProcessKind::kContinuousAssign ||
            pk == ir::SimProcessKind::kGatePrimitive) {
          has_cont_driver = true;
          break;
        }
      }
    }
  }
  const bool is_net_or_cont =
      (meta.net_kind != NetKind::kVar) || meta.backing_net.IsValid() || has_cont_driver;
  const bool hold_var_forced = !has_proc_assign && !is_net_or_cont;

  const auto prev = state.ReadEffective(sig);
  bool changed = false;
  if (slice_w == 0u) {
    SVPP_ASSIGN_OR_RETURN(changed, state.Release(sig, hold_var_forced));
  } else {
    SVPP_ASSIGN_OR_RETURN(changed, state.ReleaseSlice(sig, slice_lsb, slice_w, hold_var_forced));
  }

  if (is_net_or_cont) {
    if (meta.backing_net.IsValid() && meta.backing_net.Index() < design.nets.size()) {
      const ir::SimNet& net = design.nets[meta.backing_net.Index()];
      const auto& drv_vals = net_drivers[meta.backing_net.Index()];
      Logic4 resolved;
      if (net.resolution_fn.has_value()) {
        const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
        resolved = ResolveUserNettype(design, state, net, drv_vals, cur_now);
      } else if (net.is_real && !drv_vals.empty()) {
        resolved = drv_vals.back().Resize(net.width, false);
      } else {
        std::vector<Logic4> full_drivers;
        full_drivers.reserve(net.drivers.size());
        for (size_t i = 0; i < net.drivers.size(); ++i) {
          const ir::NetDriverSlot& ds = net.drivers[i];
          if (ds.bit_lsb == 0u && ds.width == net.width) {
            full_drivers.push_back(drv_vals[i]);
          } else {
            Logic4 padded = Logic4::AllZ(net.width, false);
            const Logic4& dv = drv_vals[i];
            for (uint32_t b = 0; b < ds.width && (ds.bit_lsb + b) < net.width; ++b) {
              padded.SetBit(ds.bit_lsb + b, dv.Bit(b));
            }
            full_drivers.push_back(std::move(padded));
          }
        }
        resolved = Logic4::ResolveTri(full_drivers, net.width, net.kind);
      }
      const auto dep_st = state.Deposit(sig, resolved);
      (void)dep_st;
    } else if (has_cont_driver && sig.Index() < continuous_writers.size()) {
      for (ProcessId cpid : continuous_writers[sig.Index()]) {
        if (cpid.Index() >= design.processes.size()) {
          continue;
        }
        const ir::SimProcess& cproc = design.processes[cpid.Index()];
        if (cproc.kind == ir::SimProcessKind::kContinuousAssign && cproc.body != nullptr) {
          if (const auto* asgn = std::get_if<ir::AssignIrStmt>(&cproc.body->node);
              asgn != nullptr && asgn->rhs != nullptr) {
            if (const auto* sl = std::get_if<ir::SignalLval>(&asgn->lhs.target);
                sl != nullptr && sl->signal == sig && !sl->slice.has_value()) {
              const EvalVal cv = EvalExpr(design, state, *asgn->rhs, {}, now, 0, meta.width);
              Logic4 sized = ResizeForAssign(cv.logic, meta.width, meta.is_signed);
              if (!meta.four_state) {
                sized = sized.ToTwoState();
              }
              const auto dep_st = state.Deposit(sig, sized);
              (void)dep_st;
              continue;
            }
          }
          EnqueueActive(cpid);
        } else if (cproc.kind == ir::SimProcessKind::kContinuousAssign ||
                   cproc.kind == ir::SimProcessKind::kGatePrimitive) {
          EnqueueActive(cpid);
        }
      }
    }
  }

  if (has_proc_assign) {
    ReapplyProcAssignOnRelease(design, state, sig, now);
  }

  if (prev.has_value()) {
    if (const auto cur = state.ReadEffective(sig); cur.has_value()) {
      if (changed || !detail::EvalCaseEq(*prev, *cur, false).IsTrue()) {
        OnSignalChanged(sig, *prev, *cur, driver);
      }
    }
  }
  return OkStatus();
}

void Kernel::Impl::ReevalDynamicForcesOnDepChange(const ir::SimDesign& design, StateBuffer& state,
                                                  SignalId dep_sig, uint64_t now) {
  if (in_force_reeval_ || !dep_sig.IsValid() || dep_sig.Index() >= force_fanout.size() ||
      force_fanout[dep_sig.Index()].empty()) {
    return;
  }
  in_force_reeval_ = true;
  const std::vector<SignalId> targets = force_fanout[dep_sig.Index()];
  for (SignalId target : targets) {
    const auto it = active_dynamic_forces.find(target.raw);
    if (it == active_dynamic_forces.end()) {
      continue;
    }
    const ir::SimSignal& meta = design.signals[target.Index()];
    const std::vector<ActiveForceEntry> snap = it->second;
    for (const ActiveForceEntry& e : snap) {
      if (e.rhs == nullptr) {
        continue;
      }
      if (std::ranges::find(e.rhs_reads, dep_sig) == e.rhs_reads.end()) {
        continue;
      }
      const uint32_t target_w = (e.width > 0u) ? e.width : meta.width;
      const EvalVal v = EvalExpr(design, state, *e.rhs, e.locals_snapshot, now, 0, target_w);
      const auto prev = state.ReadEffective(target);
      Result<bool> ch = false;
      if (e.width == 0u) {
        Logic4 sized = ResizeForAssign(v.logic, meta.width, meta.is_signed);
        if (!meta.four_state) {
          sized = sized.ToTwoState();
        }
        ch = state.Force(target, sized);
      } else {
        ch = state.ForceSlice(target, e.lsb, e.width, v.logic);
      }
      if (ch.has_value() && *ch && prev.has_value()) {
        if (const auto cur = state.ReadEffective(target); cur.has_value()) {
          OnSignalChanged(target, *prev, *cur, ProcessId::Invalid());
        }
      }
    }
  }
  in_force_reeval_ = false;
}

void Kernel::Impl::RequeueActiveFront(ProcessId pid) {
  if (!pid.IsValid() || pid.Index() >= procs.size()) {
    return;
  }
  ProcRuntime& pr = procs[pid.Index()];
  if (!pr.queued_active && !pr.finished && !pr.suspended && !pr.killed) {
    pr.queued_active = true;
    if (pr.is_reactive) {
      reactive_queue.push_front(pid);
    } else {
      active_queue.push_front(pid);
    }
  }
}

Status Kernel::ForceSignal(std::string_view path, const Logic4& val) {
  const auto sid = design_.FindSignal(path);
  if (!sid.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("unknown signal '{}'", path)));
  }
  if (!design_.IsSignalDebugAllowed(*sid)) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, "force denied by IEEE 1735 IP protection debug rights"));
  }
  return impl_->ApplyForce(design_, state_, *sid, val, ProcessId::Invalid());
}

Status Kernel::ReleaseSignal(std::string_view path) {
  const auto sid = design_.FindSignal(path);
  if (!sid.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("unknown signal '{}'", path)));
  }
  if (!design_.IsSignalDebugAllowed(*sid)) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, "release denied by IEEE 1735 IP protection debug rights"));
  }
  return impl_->ApplyRelease(design_, state_, *sid, ProcessId::Invalid());
}

Status Kernel::DepositSignal(std::string_view path, const Logic4& val) {
  const auto sid = design_.FindSignal(path);
  if (!sid.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("unknown signal '{}'", path)));
  }
  if (!design_.IsSignalDebugAllowed(*sid)) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, "deposit denied by IEEE 1735 IP protection debug rights"));
  }
  return ExternalDeposit(*sid, val);
}

std::vector<ActiveForceInfo> Kernel::ActiveForces() const {
  std::vector<ActiveForceInfo> out;
  for (const ir::SimSignal& s : design_.signals) {
    if (state_.IsForced(s.id)) {
      const auto eff = state_.ReadEffective(s.id);
      out.push_back(ActiveForceInfo{
          .id = s.id,
          .path = s.full_path,
          .value = eff.has_value() ? eff->FormatCompactSv() : "unknown",
      });
    }
  }
  return out;
}

DebugController& Kernel::Debugger() noexcept {
  return impl_->debugger;
}

const DebugController& Kernel::Debugger() const noexcept {
  return impl_->debugger;
}

Result<RunResult> Kernel::RunFor(uint64_t duration) {
  const uint64_t target = (std::numeric_limits<uint64_t>::max() - now_ < duration)
                              ? std::numeric_limits<uint64_t>::max()
                              : (now_ + duration);
  return RunUntil(target);
}

Result<RunResult> Kernel::RunUntil(uint64_t target_time) {
  return impl_->RunSlice(Impl::RunSliceOpts{
      .max_time = target_time,
      .strict_time_limit = false,
      .run_final_on_done = true,
      .stop_on_time_limit_pauses = true,
  });
}

Result<RunResult> Kernel::StepTime(uint64_t steps) {
  return impl_->RunSlice(Impl::RunSliceOpts{
      .max_time = options_.max_time,
      .strict_time_limit = false,
      .run_final_on_done = true,
      .stop_on_time_limit_pauses = true,
      .max_time_steps = std::max<uint64_t>(1u, steps),
  });
}

Result<RunResult> Kernel::StepDelta(uint64_t deltas) {
  return impl_->RunSlice(Impl::RunSliceOpts{
      .max_time = options_.max_time,
      .strict_time_limit = false,
      .run_final_on_done = true,
      .stop_on_time_limit_pauses = true,
      .max_deltas = std::max<uint64_t>(1u, deltas),
  });
}

bool Kernel::TestPlusarg(std::string_view prefix) const noexcept {
  return MatchTestPlusarg(options_.plusargs, prefix);
}

std::optional<ParsedPlusargValue> Kernel::ValuePlusarg(std::string_view fmt_str, uint32_t width,
                                                       bool is_signed) const {
  return MatchValuePlusarg(options_.plusargs, fmt_str, width, is_signed);
}

uint64_t Kernel::PrngState() const noexcept {
  return impl_->prng_state;
}

void Kernel::SetPrngState(uint64_t state) noexcept {
  impl_->prng_state = state;
}

uint64_t Kernel::NextPrng() noexcept {
  // Deterministic SplitMix64 generator (zero platform/stdlib variance).
  uint64_t z = (impl_->prng_state += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31u);
}

bool Kernel::IsFinished() const noexcept {
  return impl_->finished;
}

uint32_t Kernel::CurrentDelta() const noexcept {
  return impl_->current_delta;
}

uint64_t Kernel::TotalDeltas() const noexcept {
  return impl_->delta_count;
}

}  // namespace svpp::sim
