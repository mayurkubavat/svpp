// =============================================================================
// kernel_gls_tchk.cpp — IEEE 1800-2023 §31 System Timing Check Evaluators
// =============================================================================

/// @file kernel_gls_tchk.cpp
/// @brief IEEE 1800-2023 §31 system timing check evaluators (`$setup`, `$hold`, `$setuphold`,
/// `$recovery`, `$removal`, `$width`, `$period`, `$skew`).

#include <fmt/format.h>

#include <cmath>
#include <string>

#include "kernel_ops_internal.hpp"
#include "svpp/sim/gls_timing.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] int64_t RoundToTicks(double v) noexcept {
  return detail::SafeDoubleToI64(v);
}

}  // namespace

void GlsTimingEngine::EvaluateTimingCheckOnRef(size_t tc_idx, StateBuffer& state, uint64_t now) {
  RuntimeTimingCheck& tc = timing_checks_[tc_idx];
  const ir::TfileAction waiver = EffectiveWaiverForScope(tc.ir.scope);
  if (waiver == ir::TfileAction::kTcheckOff) {
    ++stats_.waived_checks;
    return;
  }
  if (!EvalTimingCondition(tc.ir.ref_cond, state) ||
      !EvalTimingCondition(tc.ir.timestamp_cond, state)) {
    return;
  }

  ++stats_.timing_checks_evaluated;
  const auto t_ref = static_cast<int64_t>(now);

  switch (tc.ir.kind) {
    case ir::TimingCheckKind::kSetup: {
      if (tc.has_last_data) {
        const int64_t diff = t_ref - static_cast<int64_t>(tc.last_data_time);
        if (diff >= 0 && diff < tc.eff_limit1_ticks) {
          ReportViolation(tc_idx, state, now, diff, tc.eff_limit1_ticks, "setup violation");
        }
      }
      break;
    }
    case ir::TimingCheckKind::kHold:
    case ir::TimingCheckKind::kSkew:
      break;
    case ir::TimingCheckKind::kTimeSkew: {
      if (!tc.skew_ref_armed || tc.ir.remain_active_flag) {
        tc.skew_ref_armed = true;
        tc.skew_ref_time = now;
        const uint64_t gen = ++tc.skew_ref_gen;
        if (!tc.ir.event_based_flag && tc.eff_limit1_ticks >= 0) {
          const uint64_t expire_t = now + static_cast<uint64_t>(tc.eff_limit1_ticks) + 1u;
          skew_timers_by_time_[expire_t].push_back(
              SkewTimerEvent{.tc_idx = tc_idx, .is_ref_arm = true, .gen = gen});
          wake_fn_(expire_t);
        }
      }
      break;
    }
    case ir::TimingCheckKind::kFullSkew: {
      if (tc.skew_data_expired) {
        tc.skew_data_expired = false;
      } else if (tc.skew_data_armed) {
        const int64_t diff = t_ref - static_cast<int64_t>(tc.skew_data_time);
        if (diff > tc.eff_limit2_ticks) {
          ReportViolation(tc_idx, state, now, diff, tc.eff_limit2_ticks,
                          "fullskew data-to-ref violation");
        }
        tc.skew_data_armed = false;
      } else if (!tc.skew_ref_armed || tc.ir.remain_active_flag) {
        tc.skew_ref_armed = true;
        tc.skew_ref_expired = false;
        tc.skew_ref_time = now;
        const uint64_t gen = ++tc.skew_ref_gen;
        if (!tc.ir.event_based_flag && tc.eff_limit1_ticks >= 0) {
          const uint64_t expire_t = now + static_cast<uint64_t>(tc.eff_limit1_ticks) + 1u;
          skew_timers_by_time_[expire_t].push_back(
              SkewTimerEvent{.tc_idx = tc_idx, .is_ref_arm = true, .gen = gen});
          wake_fn_(expire_t);
        }
      }
      break;
    }
    case ir::TimingCheckKind::kSetupHold: {
      // IEEE 1800 §31.3.3 / §31.9 unified window: `(t_ref - setup) < t_data < (t_ref + hold)`.
      const int64_t win_lo = t_ref - tc.eff_limit1_ticks;
      const int64_t win_hi = t_ref + tc.eff_limit2_ticks;
      for (uint64_t td_u : tc.recent_data_times) {
        const auto td = static_cast<int64_t>(td_u);
        if (td > win_lo && td < win_hi) {
          ReportViolation(tc_idx, state, now, t_ref - td, tc.eff_limit1_ticks,
                          "setuphold violation");
          break;
        }
      }
      break;
    }
    case ir::TimingCheckKind::kRecovery:
      break;
    case ir::TimingCheckKind::kRemoval: {
      if (tc.has_last_data) {
        const int64_t diff = t_ref - static_cast<int64_t>(tc.last_data_time);
        if (diff > 0 && diff < tc.eff_limit1_ticks) {
          ReportViolation(tc_idx, state, now, diff, tc.eff_limit1_ticks, "removal violation");
        }
      }
      break;
    }
    case ir::TimingCheckKind::kRecRem: {
      // IEEE 1800 §31.3.6 / §31.9 unified window: `(t_ref - removal) < t_data < (t_ref +
      // recovery)`.
      const int64_t win_lo = t_ref - tc.eff_limit2_ticks;
      const int64_t win_hi = t_ref + tc.eff_limit1_ticks;
      for (uint64_t td_u : tc.recent_data_times) {
        const auto td = static_cast<int64_t>(td_u);
        if (td > win_lo && td < win_hi) {
          ReportViolation(tc_idx, state, now, t_ref - td, tc.eff_limit2_ticks,
                          "recrem removal violation");
          break;
        }
      }
      break;
    }
    case ir::TimingCheckKind::kWidth:
      break;
    case ir::TimingCheckKind::kPeriod: {
      if (tc.has_last_ref) {
        const int64_t period = t_ref - static_cast<int64_t>(tc.last_ref_time);
        if (period < tc.eff_limit1_ticks) {
          ReportViolation(tc_idx, state, now, period, tc.eff_limit1_ticks, "period violation");
        }
      }
      break;
    }
    case ir::TimingCheckKind::kNoChange: {
      tc.nochange_active = true;
      tc.nochange_start = now;
      tc.has_nochange_end = false;
      if (tc.eff_limit1_ticks > 0) {
        const int64_t win_lo = t_ref - tc.eff_limit1_ticks;
        for (uint64_t td_u : tc.recent_data_times) {
          const auto td = static_cast<int64_t>(td_u);
          if (td > win_lo && td <= t_ref) {
            ReportViolation(tc_idx, state, now, t_ref - td, tc.eff_limit1_ticks,
                            "nochange start-offset violation");
            break;
          }
        }
      }
      break;
    }
  }

  tc.has_last_ref = true;
  tc.last_ref_time = now;
  tc.recent_ref_times.push_back(now);
  if (tc.recent_ref_times.size() > 16u) {
    tc.recent_ref_times.erase(tc.recent_ref_times.begin());
  }
}

void GlsTimingEngine::EvaluateTimingCheckOnRefOpp(size_t tc_idx, StateBuffer& state, uint64_t now) {
  RuntimeTimingCheck& tc = timing_checks_[tc_idx];
  const ir::TfileAction waiver = EffectiveWaiverForScope(tc.ir.scope);
  if (waiver == ir::TfileAction::kTcheckOff) {
    ++stats_.waived_checks;
    return;
  }
  if (tc.ir.kind == ir::TimingCheckKind::kWidth) {
    if (tc.has_last_ref) {
      ++stats_.timing_checks_evaluated;
      const int64_t width = static_cast<int64_t>(now) - static_cast<int64_t>(tc.last_ref_time);
      const int64_t threshold = tc.eff_limit2_ticks;
      if (width > threshold && width < tc.eff_limit1_ticks) {
        ReportViolation(tc_idx, state, now, width, tc.eff_limit1_ticks, "pulse width violation");
      }
    }
  } else if (tc.ir.kind == ir::TimingCheckKind::kNoChange) {
    tc.nochange_active = false;
    tc.has_nochange_end = true;
    tc.nochange_end = now;
  }
}

void GlsTimingEngine::EvaluateTimingCheckOnData(size_t tc_idx, StateBuffer& state, uint64_t now) {
  RuntimeTimingCheck& tc = timing_checks_[tc_idx];
  const ir::TfileAction waiver = EffectiveWaiverForScope(tc.ir.scope);
  if (waiver == ir::TfileAction::kTcheckOff) {
    ++stats_.waived_checks;
    return;
  }
  if (!EvalTimingCondition(tc.ir.data_cond, state) ||
      !EvalTimingCondition(tc.ir.timecheck_cond, state)) {
    return;
  }

  ++stats_.timing_checks_evaluated;
  const auto t_data = static_cast<int64_t>(now);

  switch (tc.ir.kind) {
    case ir::TimingCheckKind::kHold: {
      if (tc.has_last_ref) {
        const int64_t diff = t_data - static_cast<int64_t>(tc.last_ref_time);
        if (diff >= 0 && diff < tc.eff_limit1_ticks) {
          ReportViolation(tc_idx, state, now, diff, tc.eff_limit1_ticks, "hold violation");
        }
      }
      break;
    }
    case ir::TimingCheckKind::kSetupHold: {
      if (tc.has_last_ref) {
        const auto t_ref = static_cast<int64_t>(tc.last_ref_time);
        const int64_t win_lo = t_ref - tc.eff_limit1_ticks;
        const int64_t win_hi = t_ref + tc.eff_limit2_ticks;
        if (t_data > win_lo && t_data < win_hi) {
          ReportViolation(tc_idx, state, now, t_data - t_ref, tc.eff_limit2_ticks,
                          "setuphold hold violation");
        }
      }
      break;
    }
    case ir::TimingCheckKind::kRecovery: {
      if (tc.has_last_ref) {
        const int64_t diff = t_data - static_cast<int64_t>(tc.last_ref_time);
        if (diff > 0 && diff < tc.eff_limit1_ticks) {
          ReportViolation(tc_idx, state, now, diff, tc.eff_limit1_ticks, "recovery violation");
        }
      }
      break;
    }
    case ir::TimingCheckKind::kRecRem: {
      if (tc.has_last_ref) {
        const auto t_ref = static_cast<int64_t>(tc.last_ref_time);
        const int64_t win_lo = t_ref - tc.eff_limit2_ticks;
        const int64_t win_hi = t_ref + tc.eff_limit1_ticks;
        if (t_data > win_lo && t_data < win_hi) {
          ReportViolation(tc_idx, state, now, t_data - t_ref, tc.eff_limit1_ticks,
                          "recrem recovery violation");
        }
      }
      break;
    }
    case ir::TimingCheckKind::kSkew: {
      if (tc.has_last_ref) {
        const int64_t diff = t_data - static_cast<int64_t>(tc.last_ref_time);
        if (diff > tc.eff_limit1_ticks) {
          ReportViolation(tc_idx, state, now, diff, tc.eff_limit1_ticks, "skew violation");
        }
      }
      break;
    }
    case ir::TimingCheckKind::kTimeSkew: {
      if (tc.skew_ref_armed) {
        const int64_t diff = t_data - static_cast<int64_t>(tc.skew_ref_time);
        if (diff > tc.eff_limit1_ticks) {
          ReportViolation(tc_idx, state, now, diff, tc.eff_limit1_ticks, "timeskew violation");
        }
        tc.skew_ref_armed = false;
      }
      break;
    }
    case ir::TimingCheckKind::kFullSkew: {
      if (tc.skew_ref_expired) {
        tc.skew_ref_expired = false;
      } else if (tc.skew_ref_armed) {
        const int64_t diff = t_data - static_cast<int64_t>(tc.skew_ref_time);
        if (diff > tc.eff_limit1_ticks) {
          ReportViolation(tc_idx, state, now, diff, tc.eff_limit1_ticks,
                          "fullskew ref-to-data violation");
        }
        tc.skew_ref_armed = false;
      } else if (!tc.skew_data_armed || tc.ir.remain_active_flag) {
        tc.skew_data_armed = true;
        tc.skew_data_expired = false;
        tc.skew_data_time = now;
        const uint64_t gen = ++tc.skew_data_gen;
        if (!tc.ir.event_based_flag && tc.eff_limit2_ticks >= 0) {
          const uint64_t expire_t = now + static_cast<uint64_t>(tc.eff_limit2_ticks) + 1u;
          skew_timers_by_time_[expire_t].push_back(
              SkewTimerEvent{.tc_idx = tc_idx, .is_ref_arm = false, .gen = gen});
          wake_fn_(expire_t);
        }
      }
      break;
    }
    case ir::TimingCheckKind::kNoChange: {
      if (tc.nochange_active) {
        ReportViolation(tc_idx, state, now, t_data - static_cast<int64_t>(tc.nochange_start),
                        tc.eff_limit1_ticks, "nochange active-region violation");
      } else if (tc.has_nochange_end && tc.eff_limit2_ticks > 0) {
        const int64_t after_end = t_data - static_cast<int64_t>(tc.nochange_end);
        if (after_end >= 0 && after_end < tc.eff_limit2_ticks) {
          ReportViolation(tc_idx, state, now, after_end, tc.eff_limit2_ticks,
                          "nochange end-offset violation");
        }
      }
      break;
    }
    default:
      break;
  }

  tc.has_last_data = true;
  tc.last_data_time = now;
  tc.recent_data_times.push_back(now);
  if (tc.recent_data_times.size() > 16u) {
    tc.recent_data_times.erase(tc.recent_data_times.begin());
  }
}

void GlsTimingEngine::ReportViolation(size_t tc_idx, StateBuffer& state, uint64_t now,
                                      int64_t measured_ticks, int64_t limit_ticks,
                                      std::string_view detail) {
  const RuntimeTimingCheck& tc = timing_checks_[tc_idx];
  ++stats_.timing_violations;

  const ir::TfileAction waiver = EffectiveWaiverForScope(tc.ir.scope);
  const bool suppress_notifier = (waiver == ir::TfileAction::kNoNotifier);
  bool toggled = false;

  if (tc.ir.notifier_sig.IsValid()) {
    if (suppress_notifier) {
      ++stats_.waived_notifiers;
    } else {
      const auto cur = state.ReadEffective(tc.ir.notifier_sig);
      const Bit4 cur_b = (cur.has_value() && cur->Width() > 0u) ? cur->Bit(0) : Bit4::kX;
      // IEEE 1800-2023 §31.5 Table 31-8: 0->1, 1->0, X/Z->0.
      const Bit4 next_b = (cur_b == Bit4::kZero) ? Bit4::kOne : Bit4::kZero;
      Logic4 nv = Logic4::Zero(1, false);
      nv.SetBit(0, next_b);
      last_notifier_toggle_time_by_scope_[tc.ir.scope.raw] = now;
      commit_fn_(tc.ir.notifier_sig, nv);
      toggled = true;
      ++stats_.notifier_toggles;
    }
  }

  const std::string msg = fmt::format(
      "[GLS-TIMING] t={} {} in {} (ref={}, data={}, measured={}, limit={}): {}{}", now,
      ir::TimingCheckKindName(tc.ir.kind), tc.ir.scope_path, tc.ir.ref_port, tc.ir.data_port,
      measured_ticks, limit_ticks, detail, suppress_notifier ? " [notifier waived]" : "");

  violations_.push_back(TimingViolationEvent{
      .time = now,
      .kind = tc.ir.kind,
      .instance_path = tc.ir.scope_path,
      .ref_signal = tc.ir.ref_port,
      .data_signal = tc.ir.data_port,
      .notifier_signal = tc.ir.notifier_name,
      .measured_ticks = measured_ticks,
      .limit_ticks = limit_ticks,
      .notifier_toggled = toggled,
      .notifier_suppressed = suppress_notifier,
      .message = msg,
  });

  if (opts_.log_timing_violations && stdout_fn_) {
    stdout_fn_(msg + "\n");
  }
}

void GlsTimingEngine::RecomputeAllCheckLimits() {
  for (RuntimeTimingCheck& tc : timing_checks_) {
    tc.limit1_ticks = RoundToTicks(tc.ir.limit1.Select(corner_) * tc.ir.unit_to_precision_scale);
    tc.limit2_ticks = RoundToTicks(tc.ir.limit2.Select(corner_) * tc.ir.unit_to_precision_scale);
    tc.eff_limit1_ticks = tc.limit1_ticks;
    tc.eff_limit2_ticks = tc.limit2_ticks;
    tc.infeasible_negative = false;
  }
}

uint64_t GlsTimingEngine::DelayedSignalOffsetTicks(SignalId delayed_sig) const noexcept {
  if (!delayed_sig.IsValid()) {
    return 0u;
  }
  const auto it = delayed_offset_by_sig_.find(delayed_sig.raw);
  return it != delayed_offset_by_sig_.end() ? it->second : 0u;
}

void GlsTimingEngine::FlushSkewTimersAtTime(StateBuffer& state, uint64_t now) {
  const auto it = skew_timers_by_time_.find(now);
  if (it == skew_timers_by_time_.end()) {
    return;
  }
  std::vector<SkewTimerEvent> evs = std::move(it->second);
  skew_timers_by_time_.erase(it);
  if (disable_timing_checks_) {
    return;
  }
  for (const SkewTimerEvent& ev : evs) {
    if (ev.tc_idx >= timing_checks_.size()) {
      continue;
    }
    RuntimeTimingCheck& tc = timing_checks_[ev.tc_idx];
    if (EffectiveWaiverForScope(tc.ir.scope) == ir::TfileAction::kTcheckOff) {
      continue;
    }
    if (ev.is_ref_arm) {
      if (tc.skew_ref_armed && tc.skew_ref_gen == ev.gen) {
        const int64_t elapsed = static_cast<int64_t>(now) - static_cast<int64_t>(tc.skew_ref_time);
        if (elapsed > tc.eff_limit1_ticks) {
          ++stats_.timing_checks_evaluated;
          ReportViolation(ev.tc_idx, state, now, elapsed, tc.eff_limit1_ticks,
                          tc.ir.kind == ir::TimingCheckKind::kFullSkew
                              ? "fullskew ref-to-data timer violation"
                              : "timeskew timer violation");
        }
        tc.skew_ref_armed = false;
        if (tc.ir.kind == ir::TimingCheckKind::kFullSkew) {
          tc.skew_ref_expired = true;
        }
      }
    } else {
      if (tc.skew_data_armed && tc.skew_data_gen == ev.gen) {
        const int64_t elapsed = static_cast<int64_t>(now) - static_cast<int64_t>(tc.skew_data_time);
        if (elapsed > tc.eff_limit2_ticks) {
          ++stats_.timing_checks_evaluated;
          ReportViolation(ev.tc_idx, state, now, elapsed, tc.eff_limit2_ticks,
                          "fullskew data-to-ref timer violation");
        }
        tc.skew_data_armed = false;
        tc.skew_data_expired = true;
      }
    }
  }
}

}  // namespace svpp::sim
