// =============================================================================
// svpp/sim/gls_timing.hpp — IEEE 1800-2023 §29-§31 & IEEE 1497-2001 GLS Engine
// =============================================================================

/// @file gls_timing.hpp
/// @brief Gate-Level Simulation (GLS) runtime engine (`svpp::sim::GlsTimingEngine`)
///        implementing IEEE 1800-2023 §29-§31 UDPs, specify path delays, pulse
///        filtering, system timing checks, negative timing limits, IEEE 1497-2001
///        SDF annotation, and per-instance timing waivers (`tfile`).
///
/// Key subsystems integrated into `Kernel`:
/// - User-Defined Primitives (IEEE 1800 §29) with combinational and sequential
///   truth-table evaluation and notifier wildcard rows.
/// - System Timing Checks (IEEE 1800 §31.4-§31.5) for `$setup`, `$hold`,
///   `$setuphold`, `$recovery`, `$removal`, `$recrem`, `$width`, `$period`,
///   `$skew`, and `$nochange`.
/// - Negative Timing Limits (IEEE 1800 §31.9) solving internal non-negative
///   delayed reference/data wire offsets.
/// - Module Path, Interconnect, and Port Delays with `PATHPULSE$` reject/error
///   filtering, `on-detect` vs `on-event` X-injection, and transport mode.
/// - IEEE 1497-2001 SDF back-annotation (`$sdf_annotate`) and per-instance
///   `tfile` timing check waivers.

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

/// @brief Delay calculation mode for GLS module paths and SDF interconnect/port delays.
enum class GlsDelayMode : uint8_t {
  kSpecify = 0,  ///< Full specify / SDF annotated delays.
  kZero = 1,     ///< `+delay_mode_zero` / `+nospecify`: force all path delays to 0.
  kUnit = 2,     ///< `+delay_mode_unit`: force all non-zero path delays to 1 unit.
};

/// @brief Programmatic GLS timing, SDF, pulse-filtering, and waiver options.
///
/// Also controllable via runtime plusargs `+mindelays`, `+typdelays`, `+maxdelays`,
/// `+nospecify`, `+notimingchecks`, `+delay_mode_zero`, `+delay_mode_unit`,
/// `+transport_path_delays`, and `+tfile=<path>`.
struct GlsTimingOptions {
  ir::MtmCorner corner = ir::MtmCorner::kTyp;        ///< Selected min/typ/max delay corner.
  GlsDelayMode delay_mode = GlsDelayMode::kSpecify;  ///< Active path delay calculation mode.
  bool disable_specify = false;        ///< Disable specify block delays (`+nospecify`).
  bool disable_timing_checks = false;  ///< Disable all system timing checks (`+notimingchecks`).
  bool transport_path_delays =
      false;  ///< Use transport delay semantics (no inertial pulse rejection).
  std::optional<double> pulse_r_percent;  ///< Optional global pulse reject threshold percentage.
  std::optional<double> pulse_e_percent;  ///< Optional global pulse error threshold percentage.
  std::optional<ir::PulseStyle>
      pulse_style_override;  ///< Optional override for `on-detect` vs `on-event` pulse style.
  std::vector<std::filesystem::path> tfile_paths;  ///< Filesystem paths to `tfile` waiver files.
  std::vector<std::string> inline_tfiles;          ///< Inline `tfile` waiver script strings.
  bool log_timing_violations = true;  ///< Emit formatted violation messages to simulation stdout.
};

/// @brief Recorded IEEE 1800-2023 §31 timing check violation event.
struct TimingViolationEvent {
  uint64_t time = 0;  ///< Simulation timestamp of the violation.
  ir::TimingCheckKind kind = ir::TimingCheckKind::kSetup;  ///< Violated system timing check kind.
  std::string instance_path;         ///< Hierarchical instance path containing the check.
  std::string ref_signal;            ///< Reference event signal name.
  std::string data_signal;           ///< Data event signal name.
  std::string notifier_signal;       ///< Bound notifier register name (empty if none).
  int64_t measured_ticks = 0;        ///< Measured time separation in simulator ticks.
  int64_t limit_ticks = 0;           ///< Configured timing limit in simulator ticks.
  bool notifier_toggled = false;     ///< True if the notifier register was toggled.
  bool notifier_suppressed = false;  ///< True if notifier toggling was suppressed by a waiver.
  std::string message;               ///< Human-readable diagnostic message.
};

/// @brief Summary counters for GLS timing checks, pulse filtering, UDP evaluation, and SDF
///        annotation.
struct GlsTimingStats {
  uint64_t udp_evaluations = 0;          ///< Total combinational and sequential UDP evaluations.
  uint64_t path_delays_scheduled = 0;    ///< Total delayed path/interconnect deliveries scheduled.
  uint64_t pulses_rejected = 0;          ///< Pulses silently filtered below the reject limit.
  uint64_t pulse_errors_ondetect = 0;    ///< Pulse errors injecting `X` immediately (`ondetect`).
  uint64_t pulse_errors_onevent = 0;     ///< Pulse errors injecting `X` at delivery (`onevent`).
  uint64_t pulses_transport_passed = 0;  ///< Pulses preserved under transport delay mode.
  uint64_t timing_checks_evaluated = 0;  ///< Total system timing check evaluations performed.
  uint64_t timing_violations = 0;        ///< Total timing violations detected.
  uint64_t notifier_toggles = 0;         ///< Total notifier register toggles performed.
  uint64_t waived_checks = 0;            ///< Timing checks skipped via `tcheck_off` waivers.
  uint64_t waived_notifiers = 0;         ///< Notifier toggles suppressed via `no_notifier` waivers.
  uint64_t sdf_files_annotated = 0;      ///< Total SDF files or strings successfully annotated.
  uint64_t sdf_cells_annotated = 0;      ///< Total SDF `CELL` entries matched and annotated.
  uint64_t sdf_iopaths_annotated = 0;    ///< Total `IOPATH` delay entries annotated.
  uint64_t sdf_interconnects_annotated = 0;  ///< Total `INTERCONNECT` delay entries annotated.
  uint64_t sdf_ports_annotated = 0;          ///< Total `PORT` delay entries annotated.
  uint64_t sdf_tchecks_annotated = 0;        ///< Total `TIMINGCHECK` limit entries annotated.
  uint64_t gls_or_gate_switch_hooked_signals =
      0;  ///< Count of signals with `kHookGlsOrGateSwitch` currently set on `Kernel`.
};

/// @brief Runtime GLS timing, UDP, pulse-filter, SDF annotator, and waiver engine owned by
///        `Kernel`.
class GlsTimingEngine {
 public:
  /// @brief Callback invoked to commit a delayed 4-state value onto a signal.
  using CommitSignalFn = std::function<void(SignalId, const Logic4&)>;
  /// @brief Callback invoked to commit an evaluated UDP output value.
  using CommitUdpFn = std::function<void(const ir::UdpInstanceIR&, const Logic4&)>;
  /// @brief Callback invoked to schedule a kernel wakeup at an absolute future timestamp.
  using ScheduleWakeFn = std::function<void(uint64_t)>;
  /// @brief Callback invoked to emit diagnostic/violation text to simulation stdout.
  using EmitStdoutFn = std::function<void(std::string_view)>;
  /// @brief Callback invoked when dynamic SDF or VPI annotation updates hooked GLS signals.
  using HookRefreshFn = std::function<void()>;

  /// @brief Constructs the GLS timing engine for @p design and applies @p opts and @p plusargs.
  /// @param design Immutable elaborated simulation design containing specify/UDP/timing-check IR.
  /// @param opts Programmatic GLS timing options.
  /// @param plusargs Runtime simulation plusargs (without leading `'+'`).
  /// @param commit_fn Callback to commit delayed signal deliveries to the kernel.
  /// @param wake_fn Callback to schedule future kernel wakeups on the time wheel.
  /// @param stdout_fn Callback to write timing diagnostics to simulation stdout.
  /// @param commit_udp_fn Optional specialized callback for committing UDP outputs.
  GlsTimingEngine(const ir::SimDesign& design, const GlsTimingOptions& opts,
                  const std::vector<std::string>& plusargs, CommitSignalFn commit_fn,
                  ScheduleWakeFn wake_fn, EmitStdoutFn stdout_fn, CommitUdpFn commit_udp_fn = {});

  /// @brief Initializes sequential UDP states, combinational UDPs, and §31.9 delayed signals at
  ///        `t = 0`.
  /// @param state Live simulation state buffer.
  void InitializeAtZero(StateBuffer& state);

  /// @brief Intercepts writes to module-path output or SDF interconnect/port signals.
  /// @param state Live simulation state buffer.
  /// @param sig Destination signal being written.
  /// @param new_val New 4-state value being driven onto @p sig.
  /// @param now Current simulation timestamp in ticks.
  /// @return True if the write was scheduled or pulse-filtered (caller must not deposit
  ///         immediately); false if the caller should deposit normally.
  [[nodiscard]] bool InterceptTimedWrite(StateBuffer& state, SignalId sig, const Logic4& new_val,
                                         uint64_t now);

  /// @brief Notifies the engine of every committed signal value change.
  ///
  /// Drives dependent UDPs, §31.9 delayed signals, and IEEE 1800 §31 system timing checks.
  /// @param state Live simulation state buffer.
  /// @param sig Signal identifier that changed.
  /// @param old_val Previous 4-state value of @p sig.
  /// @param new_val Newly committed 4-state value of @p sig.
  /// @param now Current simulation timestamp in ticks.
  void OnSignalChanged(StateBuffer& state, SignalId sig, const Logic4& old_val,
                       const Logic4& new_val, uint64_t now);

  /// @brief Flushes all delayed path, interconnect, skew-timer, and delayed-signal deliveries
  ///        scheduled for timestamp @p now.
  /// @param state Live simulation state buffer.
  /// @param now Current simulation timestamp in ticks.
  void FlushEventsAtTime(StateBuffer& state, uint64_t now);

  /// @brief Annotates parsed IEEE 1497-2001 SDF onto the live timing engine under @p target_scope.
  /// @param sdf Parsed SDF AST/IR structure.
  /// @param sdf_label Label or filename used in diagnostics.
  /// @param target_scope Target instance scope for annotation (invalid means design root).
  /// @param corner_override Optional MTM corner overriding the engine's configured corner.
  /// @param scale_factors Per-corner `{min, typ, max}` delay scaling multipliers.
  /// @param scale_type SDF scale-type specifier (`"FROM_MINIMUM"`, `"FROM_TYPICAL"`,
  /// `"FROM_MAXIMUM"`).
  /// @param state Live simulation state buffer.
  /// @param now Current simulation timestamp in ticks.
  /// @return `OkStatus()` on success, or an annotation error status.
  [[nodiscard]] Status AnnotateSdf(const ir::SdfFile& sdf, std::string_view sdf_label,
                                   ScopeId target_scope,
                                   std::optional<ir::MtmCorner> corner_override,
                                   std::array<double, 3> scale_factors, std::string_view scale_type,
                                   StateBuffer& state, uint64_t now);

  /// @brief Loads, parses, and annotates an IEEE 1497-2001 SDF file from disk.
  /// @param path Filesystem path to the SDF file.
  /// @param target_scope Target instance scope for annotation.
  /// @param corner_override Optional MTM corner override.
  /// @param scale_factors Per-corner `{min, typ, max}` delay scaling multipliers.
  /// @param scale_type SDF scale-type specifier.
  /// @param state Live simulation state buffer.
  /// @param now Current simulation timestamp in ticks.
  /// @return `OkStatus()` on success, or an I/O / parse / annotation error status.
  [[nodiscard]] Status AnnotateSdfFile(const std::filesystem::path& path, ScopeId target_scope,
                                       std::optional<ir::MtmCorner> corner_override,
                                       std::array<double, 3> scale_factors,
                                       std::string_view scale_type, StateBuffer& state,
                                       uint64_t now);

  /// @brief Parses and annotates an in-memory IEEE 1497-2001 SDF string.
  /// @param sdf_text Raw SDF file contents.
  /// @param virtual_name Virtual filename used in diagnostics.
  /// @param target_scope Target instance scope for annotation.
  /// @param corner_override Optional MTM corner override.
  /// @param scale_factors Per-corner `{min, typ, max}` delay scaling multipliers.
  /// @param scale_type SDF scale-type specifier.
  /// @param state Live simulation state buffer.
  /// @param now Current simulation timestamp in ticks.
  /// @return `OkStatus()` on success, or a parse / annotation error status.
  [[nodiscard]] Status AnnotateSdfString(std::string_view sdf_text, std::string_view virtual_name,
                                         ScopeId target_scope,
                                         std::optional<ir::MtmCorner> corner_override,
                                         std::array<double, 3> scale_factors,
                                         std::string_view scale_type, StateBuffer& state,
                                         uint64_t now);

  /// @brief Loads timing-check waiver rules from a `tfile` on disk.
  /// @param path Filesystem path to the waiver file.
  /// @return `OkStatus()` on success, or an I/O / parse error status.
  [[nodiscard]] Status LoadTfile(const std::filesystem::path& path);

  /// @brief Parses timing-check waiver rules from an in-memory `tfile` string.
  /// @param text Raw `tfile` waiver rules text.
  /// @return `OkStatus()` on success, or a parse error status.
  [[nodiscard]] Status LoadTfileString(std::string_view text);

  /// @brief Resolves the per-instance effective waiver action for @p scope.
  /// @param scope Target elaborated scope identifier.
  /// @return Effective `ir::TfileAction` (`kTcheckOff`, `kNoNotifier`, or `kTcheckOn`).
  [[nodiscard]] ir::TfileAction EffectiveWaiverForScope(ScopeId scope) const noexcept;

  /// @brief Returns the solved non-negative §31.9 delayed-signal offset in ticks (`0` if none).
  /// @param delayed_sig Signal identifier of a delayed reference or data wire.
  /// @return Solved offset in simulator precision ticks.
  [[nodiscard]] uint64_t DelayedSignalOffsetTicks(SignalId delayed_sig) const noexcept;

  /// @brief VPI reflection view of a runtime module specify path delay and pulse limits
  ///        (IEEE 1800-2023 §38.17 / §38.28).
  struct SpecifyPathDelayView {
    ScopeId scope = ScopeId::Invalid();  ///< Enclosing module instance scope.
    std::string src_port;                ///< Source port name.
    std::string dst_port;                ///< Destination port name.
    ir::DelayTuple delays;               ///< Active path delay tuple.
    double delay_scale = 1.0;            ///< Scale factor converting delay units to ticks.
    bool has_pathpulse = false;          ///< True if explicit `PATHPULSE$` limits are attached.
    ir::DelayTriplet pulse_reject;       ///< Pulse reject limit triplet.
    ir::DelayTriplet pulse_error;        ///< Pulse error limit triplet.
    double pulse_scale = 1.0;            ///< Scale factor converting pulse limit units to ticks.
  };

  /// @brief VPI reflection view of a runtime system timing check's limits
  ///        (IEEE 1800-2023 §38.17 / §38.28).
  struct TimingCheckLimitView {
    ScopeId scope = ScopeId::Invalid();                      ///< Enclosing module instance scope.
    ir::TimingCheckKind kind = ir::TimingCheckKind::kSetup;  ///< System timing check kind.
    std::string ref_port;                                    ///< Reference port name.
    std::string data_port;                                   ///< Data port name.
    ir::DelayTriplet limit1;                                 ///< Primary timing limit triplet.
    ir::DelayTriplet limit2;  ///< Secondary timing limit triplet (if paired).
    double scale = 1.0;       ///< Scale factor converting limit units to ticks.
  };

  /// @brief Returns the total number of runtime specify paths managed by this engine.
  /// @return Number of registered specify paths.
  [[nodiscard]] size_t SpecifyPathCount() const noexcept { return specify_paths_.size(); }

  /// @brief Reads the active delay and pulse limits of specify path @p idx.
  /// @param idx Zero-based specify path index.
  /// @return Populated `SpecifyPathDelayView`, or `std::nullopt` if @p idx is out of range.
  [[nodiscard]] std::optional<SpecifyPathDelayView> GetSpecifyPathDelay(size_t idx) const;

  /// @brief Updates the active delay (and optionally `PATHPULSE$` limits) of specify path @p idx.
  /// @param idx Zero-based specify path index.
  /// @param delays New delay tuple to apply.
  /// @param scale Scale factor converting @p delays into simulator ticks.
  /// @param append If true, adds @p delays incrementally to existing values; otherwise replaces.
  /// @param pulse_re If true, updates pulse reject/error limits from @p pulse_reject / @p
  /// pulse_error.
  /// @param pulse_reject Optional pulse reject limit triplet (used when @p pulse_re is true).
  /// @param pulse_error Optional pulse error limit triplet (used when @p pulse_re is true).
  /// @return True if @p idx was valid and updated.
  [[nodiscard]] bool PutSpecifyPathDelay(size_t idx, const ir::DelayTuple& delays, double scale,
                                         bool append, bool pulse_re,
                                         const ir::DelayTriplet* pulse_reject = nullptr,
                                         const ir::DelayTriplet* pulse_error = nullptr);

  /// @brief Returns the total number of runtime system timing checks managed by this engine.
  /// @return Number of registered timing checks.
  [[nodiscard]] size_t TimingCheckCount() const noexcept { return timing_checks_.size(); }

  /// @brief Reads the active timing limits of timing check @p idx.
  /// @param idx Zero-based timing check index.
  /// @return Populated `TimingCheckLimitView`, or `std::nullopt` if @p idx is out of range.
  [[nodiscard]] std::optional<TimingCheckLimitView> GetTimingCheckLimits(size_t idx) const;

  /// @brief Updates the active timing limits of timing check @p idx.
  /// @param idx Zero-based timing check index.
  /// @param limit1 Primary timing limit triplet.
  /// @param limit2 Optional secondary timing limit triplet.
  /// @param scale Scale factor converting limits into simulator ticks.
  /// @param append If true, adds limits incrementally; otherwise replaces.
  /// @return True if @p idx was valid and updated.
  [[nodiscard]] bool PutTimingCheckLimits(size_t idx, const ir::DelayTriplet& limit1,
                                          const std::optional<ir::DelayTriplet>& limit2,
                                          double scale, bool append);

  /// @brief Reads any SDF port/interconnect delay attached to @p sig.
  /// @param sig Target signal identifier.
  /// @return Pair of `(DelayTuple, scale)` if @p sig has an annotated port/interconnect delay,
  ///         or `std::nullopt`.
  [[nodiscard]] std::optional<std::pair<ir::DelayTuple, double>> GetSignalPortDelay(
      SignalId sig) const;

  /// @brief Sets or increments the port/interconnect delay attached to @p sig.
  /// @param sig Target signal identifier.
  /// @param delays Delay tuple to apply.
  /// @param scale Scale factor converting @p delays into simulator ticks.
  /// @param append If true, adds incrementally to existing port delay; otherwise replaces.
  void PutSignalPortDelay(SignalId sig, const ir::DelayTuple& delays, double scale, bool append);

  /// @brief Appends all `SignalId`s currently referenced by active UDPs, §31.9 delayed-wire links,
  ///        specify paths, SDF port/interconnect delays, and timing checks (respecting
  ///        `+nospecify` and `+notimingchecks`) into @p out.
  /// @param out Destination vector receiving deduplicated hooked signal identifiers.
  void CollectHookedSignals(std::vector<SignalId>& out) const;

  /// @brief Registers an optional callback invoked whenever dynamic SDF or VPI delay annotation
  ///        mutates the set of hooked GLS signals.
  /// @param fn Callback notified after index rebuilds on dynamic annotation.
  void SetHookRefreshCallback(HookRefreshFn fn) { hook_refresh_fn_ = std::move(fn); }

  /// @brief Returns true if @p sig has an active specify module-path or SDF
  ///        interconnect/port delay annotation requiring timed write interception.
  /// @param sig Target signal identifier.
  /// @return True when @p sig is timed by an active path, interconnect, or port delay.
  [[nodiscard]] bool IsTimedSignal(SignalId sig) const noexcept {
    return !disable_specify_ && delay_mode_ != GlsDelayMode::kZero && sig.IsValid() &&
           sig.Index() < is_timed_sig_.size() && is_timed_sig_[sig.Index()] != 0u;
  }

  /// @brief Returns the effective min/typ/max timing corner after plusarg overrides.
  /// @return Active `ir::MtmCorner`.
  [[nodiscard]] ir::MtmCorner EffectiveCorner() const noexcept { return corner_; }

  /// @brief Returns the effective GLS delay calculation mode after plusarg overrides.
  /// @return Active `GlsDelayMode`.
  [[nodiscard]] GlsDelayMode EffectiveDelayMode() const noexcept { return delay_mode_; }

  /// @brief Returns true if specify block delays are disabled.
  /// @return True when specify delays are disabled.
  [[nodiscard]] bool SpecifyDisabled() const noexcept { return disable_specify_; }

  /// @brief Returns true if all system timing checks are disabled.
  /// @return True when timing checks are disabled.
  [[nodiscard]] bool TimingChecksDisabled() const noexcept { return disable_timing_checks_; }

  /// @brief Returns accumulated GLS execution and annotation statistics.
  /// @return Const reference to `GlsTimingStats`.
  [[nodiscard]] const GlsTimingStats& Stats() const noexcept { return stats_; }

  /// @brief Returns all timing check violations recorded during the simulation.
  /// @return Const reference to the violation event log.
  [[nodiscard]] const std::vector<TimingViolationEvent>& Violations() const noexcept {
    return violations_;
  }

  /// @brief Returns all structured SDF and negative-timing diagnostics emitted so far.
  /// @return Const reference to the diagnostic log.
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
  HookRefreshFn hook_refresh_fn_;

  std::vector<Bit4> udp_states_;
  std::vector<std::vector<std::pair<size_t, size_t>>> udp_by_input_sig_;

  std::vector<RuntimeSpecifyPath> specify_paths_;
  std::vector<std::vector<size_t>> paths_by_dst_sig_;
  std::unordered_map<uint32_t, RuntimePortDelay> port_delays_by_sig_;
  std::vector<uint8_t> is_timed_sig_;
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
