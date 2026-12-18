// =============================================================================
// svpp/sim/gls_timing.hpp — IEEE 1800-2023 §29-§31 & IEEE 1497-2001 GLS Engine
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Runtime Gate-Level Simulation (GLS) timing engine integrated into `Kernel`:
//
//   1. User-Defined Primitives (§29): evaluates combinational & sequential UDP
//      truth tables, including notifier wildcard rows (`*`, `?`, `(??)`).
//   2. System Timing Checks (§31.4-§31.5): evaluates all 10 IEEE timing checks
//      (`$setup`, `$hold`, `$setuphold`, `$recovery`, `$removal`, `$recrem`,
//      `$width`, `$period`, `$skew`, `$nochange`), toggling notifier registers
//      on violation to inject X onto sequential outputs.
//   3. Negative Timing Limits (§31.9): solves non-negative internal delays for
//      `delayed_ref` / `delayed_data` wires preserving exact negative setup/hold
//      and recovery/removal sampling order; diagnoses infeasible conflicts.
//   4. Module Path & Interconnect Delays + Pulse Filtering (§30.4.4-§30.4.6):
//      applies `IOPATH`, `INTERCONNECT`, and `PORT` delays with `PATHPULSE$`
//      reject/error filtering, `on-detect` vs `on-event` X-injection, and
//      transport mode (`reject=0, error=0`).
//   5. IEEE 1497-2001 SDF Annotation (`$sdf_annotate`, `+mindelays`, `+typdelays`,
//      `+maxdelays`, `+nospecify`, `+notimingchecks`, zero/unit delay modes)
//      with `DIVIDER` `.`/`/` + escaped-identifier resolution and structured
//      diagnostics (`SdfDiagnostic`).
//   6. Per-Instance Timing Waivers (`tfile` / `+tfile=<path>`): selectively
//      applies `tcheck_off` / `no_notifier` / `tcheck_on` per instance or module
//      (e.g. 1st-stage CDC synchronizer flop waived, 2nd-stage flop checked).
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim {

/// Delay calculation mode for GLS module paths and SDF interconnect/port delays.
enum class GlsDelayMode : uint8_t {
  kSpecify = 0,  ///< Full specify / SDF annotated delays.
  kZero = 1,     ///< `+delay_mode_zero` / `+nospecify`: force all path delays to 0.
  kUnit = 2,     ///< `+delay_mode_unit`: force all non-zero path delays to 1 unit.
};

/// Programmatic GLS timing, SDF, pulse-filtering, and waiver options (also controllable via
/// runtime plusargs `+mindelays`, `+typdelays`, `+maxdelays`, `+nospecify`, `+notimingchecks`,
/// `+delay_mode_zero`, `+delay_mode_unit`, `+transport_path_delays`, `+tfile=<path>`).
struct GlsTimingOptions {
  ir::MtmCorner corner = ir::MtmCorner::kTyp;
  GlsDelayMode delay_mode = GlsDelayMode::kSpecify;
  bool disable_specify = false;
  bool disable_timing_checks = false;
  bool transport_path_delays = false;
  std::optional<double> pulse_r_percent;
  std::optional<double> pulse_e_percent;
  std::optional<ir::PulseStyle> pulse_style_override;
  std::vector<std::filesystem::path> tfile_paths;
  std::vector<std::string> inline_tfiles;
  bool log_timing_violations = true;
};

/// Recorded IEEE 1800-2023 §31 timing check violation event.
struct TimingViolationEvent {
  uint64_t time = 0;
  ir::TimingCheckKind kind = ir::TimingCheckKind::kSetup;
  std::string instance_path;
  std::string ref_signal;
  std::string data_signal;
  std::string notifier_signal;
  int64_t measured_ticks = 0;
  int64_t limit_ticks = 0;
  bool notifier_toggled = false;
  bool notifier_suppressed = false;
  std::string message;
};

/// Summary counters for GLS timing checks, pulse filtering, UDP evaluation, and SDF annotation.
struct GlsTimingStats {
  uint64_t udp_evaluations = 0;
  uint64_t path_delays_scheduled = 0;
  uint64_t pulses_rejected = 0;
  uint64_t pulse_errors_ondetect = 0;
  uint64_t pulse_errors_onevent = 0;
  uint64_t pulses_transport_passed = 0;
  uint64_t timing_checks_evaluated = 0;
  uint64_t timing_violations = 0;
  uint64_t notifier_toggles = 0;
  uint64_t waived_checks = 0;
  uint64_t waived_notifiers = 0;
  uint64_t sdf_files_annotated = 0;
  uint64_t sdf_cells_annotated = 0;
  uint64_t sdf_iopaths_annotated = 0;
  uint64_t sdf_interconnects_annotated = 0;
  uint64_t sdf_ports_annotated = 0;
  uint64_t sdf_tchecks_annotated = 0;
};

/// Runtime GLS timing, UDP, pulse-filter, SDF annotator, and waiver engine owned by `Kernel`.
class GlsTimingEngine {
 public:
  using CommitSignalFn = std::function<void(SignalId, const Logic4&)>;
  using CommitUdpFn = std::function<void(const ir::UdpInstanceIR&, const Logic4&)>;
  using ScheduleWakeFn = std::function<void(uint64_t)>;
  using EmitStdoutFn = std::function<void(std::string_view)>;

  GlsTimingEngine(const ir::SimDesign& design, const GlsTimingOptions& opts,
                  const std::vector<std::string>& plusargs, CommitSignalFn commit_fn,
                  ScheduleWakeFn wake_fn, EmitStdoutFn stdout_fn, CommitUdpFn commit_udp_fn = {});

  /// Initializes sequential UDP states, combinational UDPs, and §31.9 delayed signals at `t=0`.
  void InitializeAtZero(StateBuffer& state);

  /// Intercepts writes to module-path output or SDF interconnect/port signals.
  /// Returns `true` if the write was scheduled/filtered (caller must NOT deposit immediately).
  [[nodiscard]] bool InterceptTimedWrite(StateBuffer& state, SignalId sig, const Logic4& new_val,
                                         uint64_t now);

  /// Notifies the engine of every committed signal value change (drives UDPs, delayed signals,
  /// and IEEE 1800 §31 timing checks).
  void OnSignalChanged(StateBuffer& state, SignalId sig, const Logic4& old_val,
                       const Logic4& new_val, uint64_t now);

  /// Flushes all delayed path/interconnect/delayed-signal deliveries scheduled for timestamp `now`.
  void FlushEventsAtTime(StateBuffer& state, uint64_t now);

  /// Annotates parsed IEEE 1497-2001 SDF onto the live timing engine under `target_scope`.
  [[nodiscard]] Status AnnotateSdf(const ir::SdfFile& sdf, std::string_view sdf_label,
                                   ScopeId target_scope,
                                   std::optional<ir::MtmCorner> corner_override,
                                   std::array<double, 3> scale_factors, std::string_view scale_type,
                                   StateBuffer& state, uint64_t now);

  /// Loads and annotates an SDF file from disk.
  [[nodiscard]] Status AnnotateSdfFile(const std::filesystem::path& path, ScopeId target_scope,
                                       std::optional<ir::MtmCorner> corner_override,
                                       std::array<double, 3> scale_factors,
                                       std::string_view scale_type, StateBuffer& state,
                                       uint64_t now);

  /// Parses and annotates an in-memory SDF string.
  [[nodiscard]] Status AnnotateSdfString(std::string_view sdf_text, std::string_view virtual_name,
                                         ScopeId target_scope,
                                         std::optional<ir::MtmCorner> corner_override,
                                         std::array<double, 3> scale_factors,
                                         std::string_view scale_type, StateBuffer& state,
                                         uint64_t now);

  /// Loads timing-check waiver rules from a `tfile` on disk.
  [[nodiscard]] Status LoadTfile(const std::filesystem::path& path);

  /// Parses timing-check waiver rules from an in-memory `tfile` string.
  [[nodiscard]] Status LoadTfileString(std::string_view text);

  /// Resolves per-instance effective waiver action (`kTcheckOff`, `kNoNotifier`, `kTcheckOn`).
  [[nodiscard]] ir::TfileAction EffectiveWaiverForScope(ScopeId scope) const noexcept;

  /// Returns solved non-negative §31.9 delayed-signal offset in ticks (0 if none).
  [[nodiscard]] uint64_t DelayedSignalOffsetTicks(SignalId delayed_sig) const noexcept;

  /// Live VPI delay reflection & mutation helpers (IEEE 1800-2023 §38.17 / §38.28).
  struct SpecifyPathDelayView {
    ScopeId scope = ScopeId::Invalid();
    std::string src_port;
    std::string dst_port;
    ir::DelayTuple delays;
    double delay_scale = 1.0;
    bool has_pathpulse = false;
    ir::DelayTriplet pulse_reject;
    ir::DelayTriplet pulse_error;
    double pulse_scale = 1.0;
  };
  struct TimingCheckLimitView {
    ScopeId scope = ScopeId::Invalid();
    ir::TimingCheckKind kind = ir::TimingCheckKind::kSetup;
    std::string ref_port;
    std::string data_port;
    ir::DelayTriplet limit1;
    ir::DelayTriplet limit2;
    double scale = 1.0;
  };
  [[nodiscard]] size_t SpecifyPathCount() const noexcept { return specify_paths_.size(); }
  [[nodiscard]] std::optional<SpecifyPathDelayView> GetSpecifyPathDelay(size_t idx) const;
  [[nodiscard]] bool PutSpecifyPathDelay(size_t idx, const ir::DelayTuple& delays, double scale,
                                         bool append, bool pulse_re,
                                         const ir::DelayTriplet* pulse_reject = nullptr,
                                         const ir::DelayTriplet* pulse_error = nullptr);
  [[nodiscard]] size_t TimingCheckCount() const noexcept { return timing_checks_.size(); }
  [[nodiscard]] std::optional<TimingCheckLimitView> GetTimingCheckLimits(size_t idx) const;
  [[nodiscard]] bool PutTimingCheckLimits(size_t idx, const ir::DelayTriplet& limit1,
                                          const std::optional<ir::DelayTriplet>& limit2,
                                          double scale, bool append);
  [[nodiscard]] std::optional<std::pair<ir::DelayTuple, double>> GetSignalPortDelay(
      SignalId sig) const;
  void PutSignalPortDelay(SignalId sig, const ir::DelayTuple& delays, double scale, bool append);

  [[nodiscard]] ir::MtmCorner EffectiveCorner() const noexcept { return corner_; }
  [[nodiscard]] GlsDelayMode EffectiveDelayMode() const noexcept { return delay_mode_; }
  [[nodiscard]] bool SpecifyDisabled() const noexcept { return disable_specify_; }
  [[nodiscard]] bool TimingChecksDisabled() const noexcept { return disable_timing_checks_; }
  [[nodiscard]] const GlsTimingStats& Stats() const noexcept { return stats_; }
  [[nodiscard]] const std::vector<TimingViolationEvent>& Violations() const noexcept {
    return violations_;
  }
  [[nodiscard]] const std::vector<ir::SdfDiagnostic>& Diagnostics() const noexcept {
    return diagnostics_;
  }

 private:
  struct RuntimeSpecifyPath {
    ir::SpecifyPathIR ir;
    ir::DelayTuple active_delays;
    double delay_scale = 1.0;  ///< Converts `active_delays` units into simulation precision ticks.
    bool has_sdf_override = false;
  };

  struct RuntimePortDelay {
    SignalId sig = SignalId::Invalid();
    ScopeId scope = ScopeId::Invalid();
    ir::DelayTuple iopath_or_interconnect;
    double interconnect_scale = 1.0;
    bool has_interconnect = false;
    ir::DelayTuple port_delay;
    double port_scale = 1.0;
    bool has_port = false;
  };

  struct PendingDelivery {
    uint64_t deliver_time = 0;
    uint64_t origin_time = 0;
    uint64_t seq = 0;
    Logic4 value;
    bool is_error_x = false;
    bool is_notifier_x = false;
  };

  struct TimedSignalQueue {
    std::vector<PendingDelivery> pending;
    Logic4 last_scheduled_val;
    bool has_last_scheduled = false;
  };

  struct RuntimeTimingCheck {
    ir::TimingCheckIR ir;
    int64_t limit1_ticks = 0;
    int64_t limit2_ticks = 0;
    int64_t eff_limit1_ticks = 0;
    int64_t eff_limit2_ticks = 0;
    bool infeasible_negative = false;
    bool has_last_ref = false;
    uint64_t last_ref_time = 0;
    bool has_last_data = false;
    uint64_t last_data_time = 0;
    std::vector<uint64_t> recent_data_times;
    std::vector<uint64_t> recent_ref_times;
    bool nochange_active = false;
    uint64_t nochange_start = 0;
    bool has_nochange_end = false;
    uint64_t nochange_end = 0;
    bool skew_ref_armed = false;
    bool skew_ref_expired = false;
    uint64_t skew_ref_time = 0;
    uint64_t skew_ref_gen = 0;
    bool skew_data_armed = false;
    bool skew_data_expired = false;
    uint64_t skew_data_time = 0;
    uint64_t skew_data_gen = 0;
  };

  struct SkewTimerEvent {
    size_t tc_idx = 0;
    bool is_ref_arm = true;
    uint64_t gen = 0;
  };

  struct DelayedWireLink {
    SignalId orig_sig = SignalId::Invalid();
    SignalId delayed_sig = SignalId::Invalid();
    ScopeId scope = ScopeId::Invalid();
    uint64_t delay_ticks = 0;
  };

  struct DelayedWireEvent {
    SignalId delayed_sig = SignalId::Invalid();
    Logic4 value;
  };

  void ApplyPlusargs(const std::vector<std::string>& plusargs);
  void RebuildSignalIndexes();
  void RecomputeAllCheckLimits();
  void SolveNegativeLimits(std::string_view sdf_label, uint32_t sdf_line);
  void RecomputeWaivers();
  [[nodiscard]] bool EvalTimingCondition(const std::optional<ir::TimingConditionIR>& cond,
                                         const StateBuffer& state) const noexcept;
  [[nodiscard]] static bool MatchesGlsEdge(ir::GlsEdgeKind edge, Bit4 old_b, Bit4 new_b) noexcept;
  [[nodiscard]] static bool MatchesOppositeGlsEdge(ir::GlsEdgeKind edge, Bit4 old_b,
                                                   Bit4 new_b) noexcept;
  void EvalUdpInstance(size_t udp_idx, StateBuffer& state, std::optional<size_t> changed_input_pos,
                       Bit4 old_in, Bit4 new_in, uint64_t now);
  void EvaluateTimingCheckOnRef(size_t tc_idx, StateBuffer& state, uint64_t now);
  void EvaluateTimingCheckOnData(size_t tc_idx, StateBuffer& state, uint64_t now);
  void EvaluateTimingCheckOnRefOpp(size_t tc_idx, StateBuffer& state, uint64_t now);
  void FlushSkewTimersAtTime(StateBuffer& state, uint64_t now);
  void ReportViolation(size_t tc_idx, StateBuffer& state, uint64_t now, int64_t measured_ticks,
                       int64_t limit_ticks, std::string_view detail);
  void ScheduleTimedCommit(SignalId sig, uint64_t deliver_time, const Logic4& val, uint64_t now,
                           bool is_error_x, bool is_notifier_x);
  [[nodiscard]] std::vector<ScopeId> ResolveSdfInstanceScopes(std::string_view inst_path,
                                                              char divider, ScopeId root_scope,
                                                              bool is_wildcard) const;
  [[nodiscard]] std::optional<SignalId> ResolveSdfPortSignal(ScopeId scope,
                                                             std::string_view port_raw) const;
  [[nodiscard]] std::optional<SignalId> ResolveSdfInterconnectEndpoint(
      ScopeId base_scope, std::string_view endpoint_raw, char divider) const;

  const ir::SimDesign& design_;
  GlsTimingOptions opts_;
  ir::MtmCorner corner_ = ir::MtmCorner::kTyp;
  GlsDelayMode delay_mode_ = GlsDelayMode::kSpecify;
  bool disable_specify_ = false;
  bool disable_timing_checks_ = false;
  bool transport_path_delays_ = false;
  CommitSignalFn commit_fn_;
  CommitUdpFn commit_udp_fn_;
  ScheduleWakeFn wake_fn_;
  EmitStdoutFn stdout_fn_;

  std::vector<Bit4> udp_states_;
  std::vector<std::vector<std::pair<size_t, size_t>>> udp_by_input_sig_;

  std::vector<RuntimeSpecifyPath> specify_paths_;
  std::vector<std::vector<size_t>> paths_by_dst_sig_;
  std::unordered_map<uint32_t, RuntimePortDelay> port_delays_by_sig_;
  std::vector<bool> is_timed_sig_;
  std::vector<uint64_t> last_sig_change_time_;
  std::vector<Bit4> last_sig_old_bit_;
  std::vector<Bit4> last_sig_new_bit_;
  std::unordered_map<uint32_t, uint64_t> last_notifier_toggle_time_by_scope_;

  std::unordered_map<uint32_t, TimedSignalQueue> timed_queues_;
  std::map<uint64_t, std::vector<SignalId>> timed_deliveries_by_time_;
  uint64_t next_seq_ = 1;

  std::vector<RuntimeTimingCheck> timing_checks_;
  std::vector<std::vector<size_t>> checks_by_ref_sig_;
  std::vector<std::vector<size_t>> checks_by_data_sig_;
  std::map<uint64_t, std::vector<SkewTimerEvent>> skew_timers_by_time_;

  std::vector<DelayedWireLink> delayed_links_;
  std::vector<std::vector<size_t>> delayed_links_by_orig_;
  std::unordered_map<uint32_t, uint64_t> delayed_offset_by_sig_;
  std::map<uint64_t, std::vector<DelayedWireEvent>> delayed_wire_events_by_time_;

  std::vector<ir::TfileRule> waiver_rules_;
  std::vector<ir::TfileAction> scope_waivers_;

  GlsTimingStats stats_;
  std::vector<TimingViolationEvent> violations_;
  std::vector<ir::SdfDiagnostic> diagnostics_;
};

}  // namespace svpp::sim
