// =============================================================================
// svpp_sim/src/kernel_gls_timing_paths.cpp — Path Delays, Pulse Filter & Events
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements the dynamic delay-delivery and event-dispatch halves of
// `svpp::sim::GlsTimingEngine`:
//   1. `ScheduleTimedCommit`: enqueues a future signal delivery onto the
//      per-signal queue and registers a kernel wakeup timestamp.
//   2. `InterceptTimedWrite`: intercepts writes to timed signals (specify
//      module paths, SDF `INTERCONNECT`, and SDF `PORT` delays), selects the
//      winning active/conditional path delay, computes `PATHPULSE$` reject and
//      error thresholds, and applies IEEE 1800-2023 §30.4.4-§30.4.5 pulse
//      filtering:
//      - Notifier-originated `X` transitions preempt pending clock-to-q events.
//      - Transport mode (`reject == 0 && error == 0`) preserves narrow pulses.
//      - Pulses `< reject` are silently cancelled; pulses in `[reject, error)`
//        inject `X` immediately (`kOnDetect`) or at scheduled delivery
//        (`kOnEvent`).
//   3. `FlushEventsAtTime`: flushes skew timers, §31.9 delayed-wire deliveries,
//      and module-path/interconnect deliveries due at `now`.
//   4. `OnSignalChanged`: propagates §31.9 delayed wires, triggers sensitive
//      UDPs, and dispatches IEEE 1800 §31 system timing checks on reference,
//      opposite-reference (`$width`/`$nochange`), and data edges.
//
// Numeric safety invariants:
// - All floating-point delay and pulse-limit conversions use
//   `detail::SafeDoubleToU64` (saturating, NaN/inf/negative-safe) instead of
//   `std::llround`, eliminating float-to-int UB.
// - Future delivery timestamps use saturating `uint64_t` addition so extreme
//   delays never wrap around into past timestamps.
// =============================================================================

/// @file kernel_gls_timing_paths.cpp
/// @brief `GlsTimingEngine` path-delay interception, IEEE 1800 §30.4 pulse
///        filtering, timed delivery flushing, and signal-change fanout.

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "kernel_ops_internal.hpp"
#include "svpp/sim/gls_timing.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] uint64_t SaturatingAddU64(uint64_t a, uint64_t b) noexcept {
  return (b > std::numeric_limits<uint64_t>::max() - a) ? std::numeric_limits<uint64_t>::max()
                                                        : (a + b);
}

[[nodiscard]] bool IsAllZ(const Logic4& v) noexcept {
  for (uint32_t i = 0; i < v.Width(); ++i) {
    if (v.Bit(i) != Bit4::kZ) {
      return false;
    }
  }
  return v.Width() > 0u;
}

[[nodiscard]] bool HasAnyX(const Logic4& v) noexcept {
  for (uint32_t i = 0; i < v.Width(); ++i) {
    if (v.Bit(i) == Bit4::kX) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool LogicExactEq(const Logic4& a, const Logic4& b) noexcept {
  if (a.Width() != b.Width()) {
    return false;
  }
  for (uint32_t i = 0; i < a.Width(); ++i) {
    if (a.Bit(i) != b.Bit(i)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::pair<Bit4, Bit4> RepresentativeTransition(const Logic4& from,
                                                             const Logic4& to) noexcept {
  const uint32_t w = std::min(from.Width(), to.Width());
  for (uint32_t i = 0; i < w; ++i) {
    if (from.Bit(i) != to.Bit(i)) {
      return {from.Bit(i), to.Bit(i)};
    }
  }
  return {w > 0u ? from.Bit(0) : Bit4::kX, w > 0u ? to.Bit(0) : Bit4::kX};
}

}  // namespace

void GlsTimingEngine::ScheduleTimedCommit(SignalId sig, uint64_t deliver_time, const Logic4& val,
                                          uint64_t now, bool is_error_x, bool is_notifier_x) {
  TimedSignalQueue& q = timed_queues_[sig.raw];
  q.pending.push_back(PendingDelivery{
      .deliver_time = deliver_time,
      .origin_time = now,
      .seq = next_seq_++,
      .value = val,
      .is_error_x = is_error_x,
      .is_notifier_x = is_notifier_x,
  });
  q.last_scheduled_val = val;
  q.has_last_scheduled = true;
  auto& slot = timed_deliveries_by_time_[deliver_time];
  if (std::ranges::find(slot, sig) == slot.end()) {
    slot.push_back(sig);
  }
  wake_fn_(deliver_time);
}

bool GlsTimingEngine::InterceptTimedWrite(StateBuffer& state, SignalId sig, const Logic4& new_val,
                                          uint64_t now) {
  if (disable_specify_ || delay_mode_ == GlsDelayMode::kZero || !sig.IsValid() ||
      sig.Index() >= is_timed_sig_.size() || !is_timed_sig_[sig.Index()]) {
    return false;
  }

  const auto cur_opt = state.ReadEffective(sig);
  if (!cur_opt.has_value()) {
    return false;
  }
  const Logic4& cur_val = *cur_opt;

  // Allow `t=0` initial wire stabilization (`Z -> initial`) without artificial delay/pulse error.
  if (now == 0u && IsAllZ(cur_val)) {
    return false;
  }

  // Determine the baseline value we are transitioning from (latest pending scheduled value, or
  // current state if no pending events).
  TimedSignalQueue& tq = timed_queues_[sig.raw];
  const Logic4& base_val = (!tq.pending.empty()) ? tq.pending.back().value : cur_val;
  if (LogicExactEq(base_val, new_val)) {
    return !tq.pending.empty();
  }

  const auto [from_b, to_b] = RepresentativeTransition(base_val, new_val);
  double delay_ticks_d = 0.0;
  bool has_pathpulse = false;
  uint64_t reject_ticks = 0;
  uint64_t error_ticks = 0;
  ir::PulseStyle pstyle = ir::PulseStyle::kOnEvent;
  bool found_delay_rule = false;

  // 1. Check module specify paths targeting `sig` (IOPATH).
  if (sig.Index() < paths_by_dst_sig_.size() && !paths_by_dst_sig_[sig.Index()].empty()) {
    const auto& pids = paths_by_dst_sig_[sig.Index()];
    const RuntimeSpecifyPath* best = nullptr;
    uint64_t best_src_time = 0;
    bool best_had_active_edge = false;
    bool best_was_cond = false;

    for (size_t pi : pids) {
      const RuntimeSpecifyPath& rp = specify_paths_[pi];
      if (!rp.ir.is_ifnone && !EvalTimingCondition(rp.ir.cond, state)) {
        continue;
      }
      if (rp.ir.is_ifnone && best != nullptr && best_was_cond) {
        continue;
      }
      const SignalId src = rp.ir.src_sig;
      bool edge_match_now = false;
      uint64_t src_t = 0;
      if (src.IsValid() && src.Index() < last_sig_change_time_.size() &&
          last_sig_change_time_[src.Index()] != UINT64_MAX) {
        src_t = last_sig_change_time_[src.Index()];
        if (src_t == now) {
          edge_match_now = !rp.ir.is_edge_sensitive ||
                           MatchesGlsEdge(rp.ir.src_edge, last_sig_old_bit_[src.Index()],
                                          last_sig_new_bit_[src.Index()]);
        }
      }
      const bool is_cond = rp.ir.cond.has_value();
      if (best == nullptr || (edge_match_now && !best_had_active_edge) ||
          (edge_match_now == best_had_active_edge && is_cond && !best_was_cond) ||
          (edge_match_now == best_had_active_edge && is_cond == best_was_cond &&
           src_t >= best_src_time)) {
        best = &rp;
        best_src_time = src_t;
        best_had_active_edge = edge_match_now;
        best_was_cond = is_cond;
      }
    }

    if (best != nullptr) {
      found_delay_rule = true;
      delay_ticks_d +=
          best->active_delays.SelectTransition(from_b, to_b, corner_) * best->delay_scale;
      pstyle = opts_.pulse_style_override.value_or(best->ir.pulse_style);
      if (best->ir.has_pathpulse) {
        has_pathpulse = true;
        reject_ticks = detail::SafeDoubleToU64(best->ir.pulse_reject.Select(corner_) *
                                               best->ir.unit_to_precision_scale);
        error_ticks = detail::SafeDoubleToU64(best->ir.pulse_error.Select(corner_) *
                                              best->ir.unit_to_precision_scale);
      }
    }
  }

  // 2. Add any SDF `INTERCONNECT` and/or `PORT` delays targeting `sig`.
  if (const auto pit = port_delays_by_sig_.find(sig.raw); pit != port_delays_by_sig_.end()) {
    const RuntimePortDelay& pd = pit->second;
    if (pd.has_interconnect) {
      found_delay_rule = true;
      delay_ticks_d +=
          pd.iopath_or_interconnect.SelectTransition(from_b, to_b, corner_) * pd.interconnect_scale;
    }
    if (pd.has_port) {
      found_delay_rule = true;
      delay_ticks_d += pd.port_delay.SelectTransition(from_b, to_b, corner_) * pd.port_scale;
    }
    if (opts_.pulse_style_override.has_value()) {
      pstyle = *opts_.pulse_style_override;
    }
  }

  if (!found_delay_rule) {
    return false;
  }

  uint64_t delay_ticks = detail::SafeDoubleToU64(delay_ticks_d);
  if (delay_mode_ == GlsDelayMode::kUnit && delay_ticks > 0u) {
    delay_ticks = 1u;
  }
  if (delay_ticks == 0u) {
    return false;
  }

  // Determine effective reject & error limits (IEEE 1800-2023 §30.4.4).
  if (transport_path_delays_) {
    reject_ticks = 0u;
    error_ticks = 0u;
  } else if (!has_pathpulse) {
    if (opts_.pulse_r_percent.has_value() || opts_.pulse_e_percent.has_value()) {
      const double rp = opts_.pulse_r_percent.value_or(100.0);
      const double ep = opts_.pulse_e_percent.value_or(rp);
      reject_ticks = detail::SafeDoubleToU64(static_cast<double>(delay_ticks) * (rp / 100.0));
      error_ticks = detail::SafeDoubleToU64(static_cast<double>(delay_ticks) * (ep / 100.0));
    } else {
      // Standard IEEE 1800 inertial default: reject == error == delay.
      reject_ticks = delay_ticks;
      error_ticks = delay_ticks;
    }
  }
  if (error_ticks < reject_ticks) {
    error_ticks = reject_ticks;
  }

  const uint64_t t_new = SaturatingAddU64(now, delay_ticks);
  ++stats_.path_delays_scheduled;

  // Check whether this X transition originated from a timing-check notifier toggle in this scope.
  bool is_notifier_x = false;
  if (HasAnyX(new_val) && sig.Index() < design_.signals.size()) {
    const ScopeId sc = design_.signals[sig.Index()].scope;
    if (const auto nit = last_notifier_toggle_time_by_scope_.find(sc.raw);
        nit != last_notifier_toggle_time_by_scope_.end() && nit->second == now) {
      is_notifier_x = true;
    }
  }

  if (is_notifier_x) {
    // Timing violation X-injection overrides any pending known clock-to-q event cleanly.
    std::erase_if(tq.pending, [&](const PendingDelivery& ev) { return ev.deliver_time >= now; });
    ScheduleTimedCommit(sig, t_new, new_val, now, false, true);
    return true;
  }

  // Transport mode (`reject == 0 && error == 0`): preserve narrow pulses without cancellation.
  if (reject_ticks == 0u && error_ticks == 0u) {
    if (!tq.pending.empty()) {
      ++stats_.pulses_transport_passed;
    }
    std::erase_if(tq.pending, [&](const PendingDelivery& ev) { return ev.deliver_time >= t_new; });
    ScheduleTimedCommit(sig, t_new, new_val, now, false, false);
    return true;
  }

  // Inertial / Pulse-Reject / Pulse-Error filtering against the most recent pending future event.
  if (!tq.pending.empty()) {
    PendingDelivery& prev_ev = tq.pending.back();
    if (prev_ev.deliver_time > now) {
      const uint64_t width = (t_new > prev_ev.deliver_time) ? (t_new - prev_ev.deliver_time) : 0u;
      if (width < reject_ticks) {
        // Silently reject pulse `< reject`.
        ++stats_.pulses_rejected;
        tq.pending.pop_back();
        const Logic4& prior_val = tq.pending.empty() ? cur_val : tq.pending.back().value;
        if (!LogicExactEq(prior_val, new_val)) {
          ScheduleTimedCommit(sig, t_new, new_val, now, false, false);
        }
        return true;
      }
      if (width < error_ticks) {
        // Pulse error (`reject <= pulse < error`): drive X on-detect or on-event.
        const Logic4 x_val = Logic4::AllX(new_val.Width(), new_val.IsSigned());
        if (pstyle == ir::PulseStyle::kOnDetect) {
          ++stats_.pulse_errors_ondetect;
          tq.pending.pop_back();
          commit_fn_(sig, x_val);
          ScheduleTimedCommit(sig, t_new, new_val, now, false, false);
        } else {
          ++stats_.pulse_errors_onevent;
          prev_ev.value = x_val;
          prev_ev.is_error_x = true;
          ScheduleTimedCommit(sig, t_new, new_val, now, false, false);
        }
        return true;
      }
    }
  }

  // Clean pulse (`width >= error`) or first pending transition.
  ScheduleTimedCommit(sig, t_new, new_val, now, false, false);
  return true;
}

void GlsTimingEngine::FlushEventsAtTime(StateBuffer& state, uint64_t now) {
  FlushSkewTimersAtTime(state, now);
  // 1. Deliver §31.9 delayed-wire events scheduled for `now`.
  if (const auto dit = delayed_wire_events_by_time_.find(now);
      dit != delayed_wire_events_by_time_.end()) {
    std::vector<DelayedWireEvent> evs = std::move(dit->second);
    delayed_wire_events_by_time_.erase(dit);
    for (const DelayedWireEvent& ev : evs) {
      commit_fn_(ev.delayed_sig, ev.value);
    }
  }

  // 2. Deliver module-path / interconnect / port-delay events scheduled for `now`.
  if (const auto tit = timed_deliveries_by_time_.find(now);
      tit != timed_deliveries_by_time_.end()) {
    std::vector<SignalId> sigs = std::move(tit->second);
    timed_deliveries_by_time_.erase(tit);
    for (SignalId sig : sigs) {
      auto qit = timed_queues_.find(sig.raw);
      if (qit == timed_queues_.end()) {
        continue;
      }
      TimedSignalQueue& tq = qit->second;
      std::optional<Logic4> deliver_val;
      size_t keep = 0;
      for (size_t i = 0; i < tq.pending.size(); ++i) {
        if (tq.pending[i].deliver_time <= now) {
          deliver_val = tq.pending[i].value;
        } else {
          if (keep != i) {
            tq.pending[keep] = std::move(tq.pending[i]);
          }
          ++keep;
        }
      }
      tq.pending.resize(keep);
      if (deliver_val.has_value()) {
        commit_fn_(sig, *deliver_val);
      }
    }
  }
}

void GlsTimingEngine::OnSignalChanged(StateBuffer& state, SignalId sig, const Logic4& old_val,
                                      const Logic4& new_val, uint64_t now) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return;
  }
  const Bit4 old_b = old_val.Width() > 0u ? old_val.Bit(0) : Bit4::kX;
  const Bit4 new_b = new_val.Width() > 0u ? new_val.Bit(0) : Bit4::kX;
  last_sig_change_time_[sig.Index()] = now;
  last_sig_old_bit_[sig.Index()] = old_b;
  last_sig_new_bit_[sig.Index()] = new_b;

  // 1. Propagate §31.9 delayed signals (`delayed_ref`, `delayed_data`) via transport delay.
  if (sig.Index() < delayed_links_by_orig_.size()) {
    for (size_t li : delayed_links_by_orig_[sig.Index()]) {
      const DelayedWireLink& link = delayed_links_[li];
      if (link.delay_ticks == 0u) {
        commit_fn_(link.delayed_sig, new_val);
      } else {
        const uint64_t deliver_t = SaturatingAddU64(now, link.delay_ticks);
        delayed_wire_events_by_time_[deliver_t].push_back(
            DelayedWireEvent{.delayed_sig = link.delayed_sig, .value = new_val});
        wake_fn_(deliver_t);
      }
    }
  }

  // 2. Evaluate sensitive UDP instances (including sequential notifier `*` / `?` rows).
  if (sig.Index() < udp_by_input_sig_.size()) {
    for (const auto& [udp_idx, input_pos] : udp_by_input_sig_[sig.Index()]) {
      EvalUdpInstance(udp_idx, state, input_pos, old_b, new_b, now);
    }
  }

  // 3. Evaluate IEEE 1800-2023 §31 system timing checks (unless globally disabled).
  if (disable_timing_checks_) {
    return;
  }

  const bool any_bit_changed = !LogicExactEq(old_val, new_val);
  auto matches_sig_edge = [&](ir::GlsEdgeKind edge) noexcept -> bool {
    if (edge == ir::GlsEdgeKind::kAny) {
      return any_bit_changed;
    }
    return MatchesGlsEdge(edge, old_b, new_b);
  };

  if (sig.Index() < checks_by_ref_sig_.size()) {
    for (size_t ti : checks_by_ref_sig_[sig.Index()]) {
      const RuntimeTimingCheck& tc = timing_checks_[ti];
      if (matches_sig_edge(tc.ir.ref_edge)) {
        EvaluateTimingCheckOnRef(ti, state, now);
      } else if ((tc.ir.kind == ir::TimingCheckKind::kWidth ||
                  tc.ir.kind == ir::TimingCheckKind::kNoChange) &&
                 MatchesOppositeGlsEdge(tc.ir.ref_edge, old_b, new_b)) {
        EvaluateTimingCheckOnRefOpp(ti, state, now);
      }
    }
  }

  if (sig.Index() < checks_by_data_sig_.size()) {
    for (size_t ti : checks_by_data_sig_[sig.Index()]) {
      const RuntimeTimingCheck& tc = timing_checks_[ti];
      if (matches_sig_edge(tc.ir.data_edge)) {
        EvaluateTimingCheckOnData(ti, state, now);
      }
    }
  }
}

}  // namespace svpp::sim
