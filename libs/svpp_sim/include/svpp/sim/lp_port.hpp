// =============================================================================
// svpp/sim/lp_port.hpp — Pure Abstract IEEE 1801 UPF Low-Power Port
// =============================================================================

/// @file lp_port.hpp
/// @brief Pure abstract IEEE 1801 UPF 3.1 low-power simulation port
///        (`svpp::sim::PowerIntentEngine`) and its structured telemetry types.
///
/// `svpp_sim` compiles with `-fno-exceptions -fno-rtti` and remains free of
/// third-party low-power, Tcl, and SystemC headers. Concrete leaf adapters
/// (such as `libs/svpp_lp`) implement `PowerIntentEngine`, catch all
/// exceptions at the boundary, and translate them into `svpp::Status` /
/// `svpp::Result<T>`.
///
/// Lifecycle hooks invoked by `Kernel::Run()`:
/// - `OnElaborate(design, state)` — bind SV regs/arrays/nets + static UPF lint
/// - `OnPostDelta(time, delta, state, chg)` — evaluate switches/iso/ret/simstate after commits
/// - `OnPreTimestep(time, state, chg)` — quiescent PST/shifter/SRAM checks + coverage
/// - `OnPostStop(state)` — flush UCIS XML / finalize power telemetry

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim {

/// @brief Corruption policy applied to non-retained state on domain power collapse.
enum class LpCorruptPolicy : uint8_t {
  kX = 0,     ///< Native 4-state IEEE 1801 `X` corruption (default for SV RTL).
  kFlip,      ///< Bitwise invert current value (`~cur`).
  kScramble,  ///< Deterministic SplitMix64 PRNG scramble from `seed ^ hash ^ epoch`.
  kJitter,    ///< Re-scramble on every active clock/timestep while OFF.
  kZero,      ///< Force all bits to `0`.
  kOne,       ///< Force all bits to `1`.
};

/// @brief Static UPF sign-off lint severity (`--lp-lint=off|warn|error`).
enum class LpLintMode : uint8_t {
  kOff = 0,  ///< Disable static UPF sign-off lint checks.
  kWarn,     ///< Report lint findings as warnings without aborting elaboration.
  kError,    ///< Fail elaboration if any static UPF lint finding is emitted.
};

/// @brief IEEE 1801 §6.2 power domain simulation state.
enum class LpSimState : uint8_t {
  kNormal = 0,                ///< Power supplies are on and domain operates normally.
  kCorrupt = 1,               ///< Power collapsed; non-retained state is corrupted.
  kCorruptOnActivity = 2,     ///< Corrupt state when sequential/combinational activity occurs.
  kCorruptStateOnChange = 3,  ///< Corrupt state on state-changing signal transitions.
};

/// @brief Category of runtime UPF power-network event emitted into telemetry.
enum class LpDomainEventKind : uint8_t {
  kEnterCorrupt = 0,       ///< Domain entered a corrupt simstate.
  kExitCorrupt,            ///< Domain returned to `NORMAL` simstate.
  kRetentionSave,          ///< Retention strategy saved register state.
  kRetentionRestore,       ///< Retention strategy restored saved register state.
  kRetentionHazard,        ///< Retention sequencing hazard detected (e.g., save while OFF).
  kIsoAssert,              ///< Isolation strategy asserted output clamp.
  kIsoDeassert,            ///< Isolation strategy released output clamp.
  kSramDisturb,            ///< Dual-rail SRAM disturb or corruption event.
  kSupplyChange,           ///< Supply net state or voltage changed.
  kLevelShifterViolation,  ///< Level-shifter voltage rule violation detected.
  kCrossDomainViolation,   ///< Unisolated cross-domain signal crossing violation.
  kPstViolation,           ///< Illegal Power State Table (PST) state or transition.
  kCheckerViolation,       ///< `bind_checker` power-aware monitor/assertion violation.
};

/// @brief Returns the canonical lowercase name of an `LpCorruptPolicy`.
/// @param p Corruption policy enumerator.
/// @return Lowercase string token (`"x"`, `"flip"`, `"scramble"`, `"jitter"`, `"zero"`, `"one"`).
[[nodiscard]] constexpr std::string_view LpCorruptPolicyName(LpCorruptPolicy p) noexcept {
  switch (p) {
    case LpCorruptPolicy::kX:
      return "x";
    case LpCorruptPolicy::kFlip:
      return "flip";
    case LpCorruptPolicy::kScramble:
      return "scramble";
    case LpCorruptPolicy::kJitter:
      return "jitter";
    case LpCorruptPolicy::kZero:
      return "zero";
    case LpCorruptPolicy::kOne:
      return "one";
  }
  return "x";
}

/// @brief Returns the IEEE 1801 uppercase name of an `LpSimState`.
/// @param s Domain simulation state enumerator.
/// @return Canonical simstate string (`"NORMAL"`, `"CORRUPT"`, etc.).
[[nodiscard]] constexpr std::string_view LpSimStateName(LpSimState s) noexcept {
  switch (s) {
    case LpSimState::kNormal:
      return "NORMAL";
    case LpSimState::kCorrupt:
      return "CORRUPT";
    case LpSimState::kCorruptOnActivity:
      return "CORRUPT_ON_ACTIVITY";
    case LpSimState::kCorruptStateOnChange:
      return "CORRUPT_STATE_ON_CHANGE";
  }
  return "CORRUPT";
}

/// @brief Returns the canonical uppercase event name for an `LpDomainEventKind`.
/// @param k Domain event kind enumerator.
/// @return Canonical event kind string (`"ENTER_CORRUPT"`, `"ISO_ASSERT"`, etc.).
[[nodiscard]] constexpr std::string_view LpDomainEventKindName(LpDomainEventKind k) noexcept {
  switch (k) {
    case LpDomainEventKind::kEnterCorrupt:
      return "ENTER_CORRUPT";
    case LpDomainEventKind::kExitCorrupt:
      return "EXIT_CORRUPT";
    case LpDomainEventKind::kRetentionSave:
      return "RETENTION_SAVE";
    case LpDomainEventKind::kRetentionRestore:
      return "RETENTION_RESTORE";
    case LpDomainEventKind::kRetentionHazard:
      return "RETENTION_HAZARD";
    case LpDomainEventKind::kIsoAssert:
      return "ISO_ASSERT";
    case LpDomainEventKind::kIsoDeassert:
      return "ISO_DEASSERT";
    case LpDomainEventKind::kSramDisturb:
      return "SRAM_DISTURB";
    case LpDomainEventKind::kSupplyChange:
      return "SUPPLY_CHANGE";
    case LpDomainEventKind::kLevelShifterViolation:
      return "LEVEL_SHIFTER_VIOLATION";
    case LpDomainEventKind::kCrossDomainViolation:
      return "CROSS_DOMAIN_VIOLATION";
    case LpDomainEventKind::kPstViolation:
      return "PST_VIOLATION";
    case LpDomainEventKind::kCheckerViolation:
      return "CHECKER_VIOLATION";
  }
  return "ENTER_CORRUPT";
}

/// @brief Structured UPF power-domain event emitted to `PhaseHook`, `WaveDb`, `FindXOrigin`, and
///        MCP.
struct PowerDomainEvent {
  uint64_t time = 0;                                          ///< Simulation time of the event.
  uint32_t delta = 0;                                         ///< Delta cycle index within `time`.
  std::string domain;                                         ///< Power domain name.
  LpDomainEventKind kind = LpDomainEventKind::kEnterCorrupt;  ///< Event category.
  std::string switch_name;                  ///< Triggering switch or strategy name.
  std::string detail;                       ///< Human-readable diagnostic detail.
  std::vector<SignalId> affected_signals;   ///< Affected runtime signal IDs.
  std::vector<std::string> affected_paths;  ///< Affected hierarchical paths.
};

/// @brief Structured Power State Table (PST) state transition event emitted at quiescent timesteps.
struct PstTransitionEvent {
  uint64_t time = 0;       ///< Simulation time of the transition.
  std::string pst_name;    ///< Power State Table name.
  std::string from_state;  ///< Previous active PST state name.
  std::string to_state;    ///< Newly entered PST state name.
  bool is_legal = true;    ///< True when the state and transition are legal in the PST.
};

/// @brief Per-domain snapshot included in `PowerSummaryReport`.
struct PowerDomainSummary {
  std::string name;                 ///< Power domain name.
  std::string primary_power_net;    ///< Primary power supply net name.
  std::string primary_ground_net;   ///< Primary ground supply net name.
  std::string simstate = "NORMAL";  ///< Current IEEE 1801 simstate string.
  std::string active_power_state;   ///< Active named domain power state (if matched).
  bool iso_asserted = false;        ///< True if any isolation strategy on the domain is active.
  bool retention_valid = false;     ///< True if saved retention state is currently valid.
  uint64_t collapse_count = 0;      ///< Number of times the domain entered a corrupt state.
};

/// @brief Per-PST snapshot included in `PowerSummaryReport`.
struct PstSummary {
  std::string name;                       ///< Power State Table name.
  std::string active_state;               ///< Current active state name (or `<ILLEGAL>`).
  bool is_legal = true;                   ///< True when `active_state` is legal.
  std::vector<std::string> legal_states;  ///< All legal state names declared in this PST.
};

/// @brief Level-shifter strategy summary (`set_level_shifter`).
struct LevelShifterSummary {
  std::string name;               ///< Strategy name.
  std::string domain;             ///< Owning power domain name.
  std::string rule;               ///< Shifting rule (`low_to_high`, `high_to_low`, `both`).
  double threshold_v = 0.05;      ///< Voltage differential threshold in volts.
  size_t bound_signal_count = 0;  ///< Number of RTL signals bound to this strategy.
};

/// @brief Library cell mapping summary (`map_power_switch`, `map_isolation_cell`,
///        `map_retention_cell`).
struct CellMappingSummary {
  std::string
      kind;  ///< Mapping kind (`"power_switch"`, `"isolation_cell"`, or `"retention_cell"`).
  std::string strategy_name;           ///< Target switch or strategy name.
  std::string domain;                  ///< Owning power domain name.
  std::vector<std::string> lib_cells;  ///< Mapped standard-cell library names.
  bool resolved = false;  ///< True if the target switch/strategy resolved at bind time.
};

/// @brief Power-aware checker binding summary (`bind_checker`).
struct BoundCheckerSummary {
  std::string instance_name;   ///< Checker instance name.
  std::string checker_module;  ///< Bound checker module or hook identifier.
  std::string target_scope;    ///< Target design hierarchy scope.
  std::string domain;          ///< Associated power domain name.
  size_t eval_count = 0;       ///< Total number of runtime evaluations.
  size_t violation_count = 0;  ///< Total number of reported violations.
};

/// @brief Runtime sample passed to a `bind_checker` power-aware monitor/assertion callback.
struct LpCheckerSample {
  uint64_t time = 0;                                 ///< Current simulation time.
  uint32_t delta = 0;                                ///< Current delta cycle.
  std::string instance_name;                         ///< Checker instance name.
  std::string checker_module;                        ///< Checker module identifier.
  std::string domain;                                ///< Associated power domain name.
  LpSimState domain_simstate = LpSimState::kNormal;  ///< Current simstate of `domain`.
  bool iso_asserted = false;                         ///< True if domain isolation is asserted.
  bool retention_valid = false;                      ///< True if domain retention data is valid.
  std::vector<std::pair<std::string, Logic4>> port_values;  ///< Sampled bound port values.
};

/// @brief Callback invoked for a UPF `bind_checker -module <name>` instance.
///
/// Returning a non-empty string reports a power-aware assertion/monitor
/// violation (`LpDomainEventKind::kCheckerViolation`).
using LpCheckerCallback = std::function<std::optional<std::string>(const LpCheckerSample&)>;

/// @brief Complete structured low-power telemetry report returned by
/// `PowerIntentEngine::Summary()`.
struct PowerSummaryReport {
  bool enabled = false;                     ///< True when UPF low-power simulation is active.
  std::string upf_source;                   ///< UPF source file path or `<inline>`.
  std::string corrupt_policy;               ///< Active corruption policy name.
  uint64_t seed = 1;                        ///< Deterministic corruption PRNG seed.
  size_t lint_count = 0;                    ///< Number of static UPF lint findings.
  std::vector<std::string> lint_findings;   ///< Diagnostic strings for each lint finding.
  std::vector<PowerDomainSummary> domains;  ///< Per-domain status summaries.
  std::vector<PstSummary> psts;             ///< Per-PST status summaries.
  std::vector<LevelShifterSummary> level_shifters;  ///< Bound level-shifter summaries.
  std::vector<CellMappingSummary> cell_mappings;    ///< Library cell mapping summaries.
  std::vector<BoundCheckerSummary> bound_checkers;  ///< Power-aware checker summaries.
  std::vector<PowerDomainEvent> events;             ///< Chronological domain event log.
  std::vector<PstTransitionEvent> pst_transitions;  ///< Chronological PST transition log.
};

/// @brief Configuration bundle used by composition roots to instantiate a `PowerIntentEngine`.
struct LpOptions {
  std::filesystem::path upf_path;                        ///< Path to sidecar UPF file.
  std::string upf_inline;                                ///< Optional inline UPF script text.
  LpLintMode lint_mode = LpLintMode::kOff;               ///< Static UPF lint enforcement mode.
  LpCorruptPolicy corrupt_policy = LpCorruptPolicy::kX;  ///< State corruption policy on collapse.
  uint64_t seed = 1;               ///< PRNG seed for scramble/jitter policies.
  std::filesystem::path ucis_out;  ///< Optional UCIS XML coverage output path.
  bool use_global_simcontext =
      false;  ///< Bind onto process-global SystemC-LP simcontext when true.
};

/// @brief Pure abstract `noexcept` IEEE 1801 UPF low-power engine port injected into `sim::Kernel`.
class PowerIntentEngine {
 public:
  /// @brief Virtual destructor.
  virtual ~PowerIntentEngine() = default;

  /// @brief Returns the active low-power backend identifier.
  /// @return Backend name string (e.g., `"systemc-lp:upf3.1"`).
  [[nodiscard]] virtual std::string_view BackendName() const noexcept = 0;

  /// @brief Elaborates UPF intent against @p design and binds SV regs/arrays/nets onto @p state.
  /// @param design Elaborated simulation design IR.
  /// @param state Live simulation state buffer to bind and initialize.
  /// @return `OkStatus()` on success, or an error if UPF loading/linting fails.
  [[nodiscard]] virtual Status OnElaborate(const ir::SimDesign& design,
                                           StateBuffer& state) noexcept = 0;

  /// @brief Evaluates power switches, isolation clamps, retention controls, domain simstate
  ///        transitions, and SRAM arrays after delta-cycle signal commits.
  /// @param time Current simulation timestamp in simulator precision ticks.
  /// @param delta Current delta-cycle index within @p time.
  /// @param state Live simulation state buffer.
  /// @param changed_signals Output list appended with any `SignalId` mutated by UPF actions.
  /// @return `OkStatus()` on success, or an error status.
  [[nodiscard]] virtual Status OnPostDelta(uint64_t time, uint32_t delta, StateBuffer& state,
                                           std::vector<SignalId>& changed_signals) noexcept = 0;

  /// @brief Performs quiescent pre-timestep PST legality, transition checks, jitter updates,
  ///        and dual-rail SRAM checks before advancing simulation time.
  /// @param time Current simulation timestamp in simulator precision ticks.
  /// @param state Live simulation state buffer.
  /// @param changed_signals Output list appended with any `SignalId` mutated by UPF actions.
  /// @return `OkStatus()` on success, or an error status.
  [[nodiscard]] virtual Status OnPreTimestep(uint64_t time, StateBuffer& state,
                                             std::vector<SignalId>& changed_signals) noexcept = 0;

  /// @brief Returns the earliest future simulation timestamp at which a pending UPF timed action
  ///        (such as a power-switch `-ack_delay`) requires a kernel wakeup, if any.
  /// @return Earliest pending wakeup timestamp in simulator precision ticks, or `std::nullopt`.
  [[nodiscard]] virtual std::optional<uint64_t> NextWakeupTime() const noexcept {
    return std::nullopt;
  }

  /// @brief Finalizes power verification at simulation stop (e.g., writes UCIS coverage).
  /// @param state Final simulation state buffer.
  /// @return `OkStatus()` on success, or an I/O / serialization error.
  [[nodiscard]] virtual Status OnPostStop(StateBuffer& state) noexcept = 0;

  /// @brief Queries a power domain's current IEEE 1801 simstate.
  /// @param domain Power domain name.
  /// @return Current `LpSimState` for @p domain.
  [[nodiscard]] virtual LpSimState QueryDomainSimstate(std::string_view domain) const noexcept = 0;

  /// @brief Queries the active state name of a Power State Table.
  /// @param pst PST name (empty queries the first registered PST).
  /// @return Active PST state name, or empty string if none is found.
  [[nodiscard]] virtual std::string QueryActivePst(std::string_view pst = "") const noexcept = 0;

  /// @brief Returns the UPF power domain owning a hierarchical signal path.
  /// @param hier_path Hierarchical RTL signal path.
  /// @return Owning power domain name, or `std::nullopt` if unbound.
  [[nodiscard]] virtual std::optional<std::string> DomainForSignal(
      std::string_view hier_path) const noexcept = 0;

  /// @brief Builds a complete structured summary of domains, PSTs, lint findings, and events.
  /// @return Populated `PowerSummaryReport`.
  [[nodiscard]] virtual PowerSummaryReport Summary() const noexcept = 0;

  /// @brief Drains newly recorded `PowerDomainEvent`s since the previous drain call.
  /// @return Vector of drained domain events.
  [[nodiscard]] virtual std::vector<PowerDomainEvent> DrainPendingEvents() noexcept = 0;

  /// @brief Drains newly recorded `PstTransitionEvent`s since the previous drain call.
  /// @return Vector of drained PST transition events.
  [[nodiscard]] virtual std::vector<PstTransitionEvent> DrainPendingPstTransitions() noexcept = 0;

  // --- IEEE 1801 `package UPF;` Supply Control & Query Seam (DPI-C) ---

  /// @brief Turns a supply net or port ON at @p voltage_v (`UPF::supply_on`).
  /// @param net_or_port Supply net or supply port name.
  /// @param voltage_v Supply voltage in volts.
  /// @return True if the supply net/port was found and updated.
  [[nodiscard]] virtual bool SupplyOn(std::string_view net_or_port, double voltage_v) noexcept = 0;

  /// @brief Turns a supply net or port OFF (`UPF::supply_off`).
  /// @param net_or_port Supply net or supply port name.
  /// @return True if the supply net/port was found and updated.
  [[nodiscard]] virtual bool SupplyOff(std::string_view net_or_port) noexcept = 0;

  /// @brief Drives a supply net or port to `PARTIAL_ON` at @p voltage_v (`UPF::supply_partial_on`).
  /// @param net_or_port Supply net or supply port name.
  /// @param voltage_v Partial-on voltage in volts.
  /// @return True if the supply net/port was found and updated.
  [[nodiscard]] virtual bool SupplyPartialOn(std::string_view net_or_port,
                                             double voltage_v) noexcept = 0;

  /// @brief Drives a supply net or port to `UNDETERMINED` (`UPF::supply_undetermined`).
  /// @param net_or_port Supply net or supply port name.
  /// @return True if the supply net/port was found and updated.
  [[nodiscard]] virtual bool SupplyUndetermined(std::string_view net_or_port) noexcept {
    (void)net_or_port;
    return false;
  }

  /// @brief Checks whether a named supply net or supply port exists.
  /// @param net_or_port Supply net or supply port name.
  /// @return True if the supply net/port exists in the elaborated UPF network.
  [[nodiscard]] virtual bool SupplyExists(std::string_view net_or_port) const noexcept {
    (void)net_or_port;
    return false;
  }

  /// @brief Queries the integer supply state code of a supply net or port.
  /// @param net_or_port Supply net or supply port name.
  /// @return Encoded IEEE 1801 supply state integer (`0` = OFF, `1` = UNDETERMINED, `2` =
  /// PARTIAL_ON, `3` = FULL_ON, `-1` = unknown).
  [[nodiscard]] virtual int GetSupplyState(std::string_view net_or_port) const noexcept = 0;

  /// @brief Queries the current voltage (in volts) of a supply net or port.
  /// @param net_or_port Supply net or supply port name.
  /// @return Current supply voltage in volts (`0.0` if OFF or unknown).
  [[nodiscard]] virtual double GetSupplyVoltage(std::string_view net_or_port) const noexcept = 0;

  /// @brief Queries a power domain's simstate as its integer enum value.
  /// @param domain Power domain name.
  /// @return Integer representation of `LpSimState` (or `-1` if unknown).
  [[nodiscard]] virtual int GetDomainSimstateInt(std::string_view domain) const noexcept = 0;

  /// @brief Dynamically binds a runtime power-aware checker instance onto @p target_scope.
  /// @param instance_name Checker instance name.
  /// @param checker_module Checker module/hook identifier.
  /// @param target_scope Target hierarchical scope path.
  /// @return True if the checker binding succeeded.
  [[nodiscard]] virtual bool BindRuntimeChecker(std::string_view instance_name,
                                                std::string_view checker_module,
                                                std::string_view target_scope) noexcept {
    (void)instance_name;
    (void)checker_module;
    (void)target_scope;
    return false;
  }

  /// @brief Registers a power-aware assertion/monitor hook for UPF `bind_checker -module <name>`.
  /// @param checker_module Checker module identifier to match.
  /// @param callback Callback invoked on bound checker evaluations.
  virtual void RegisterBindCheckerHook(
      std::string_view checker_module,
      LpCheckerCallback callback) noexcept {  // NOLINT(performance-unnecessary-value-param)
    (void)checker_module;
    (void)callback;
  }

  /// @brief Serializes live UPF power domain, supply net, switch, isolation, retention, and PST
  ///        state for deterministic checkpoint/restart.
  /// @return Serialized byte payload, or an error status.
  [[nodiscard]] virtual Result<std::vector<uint8_t>> SerializeState() const noexcept {
    return std::vector<uint8_t>{};
  }

  /// @brief Restores UPF runtime state from a previously serialized checkpoint blob.
  /// @param data Serialized UPF state bytes produced by `SerializeState()`.
  /// @param state Live simulation state buffer to synchronize with restored power intent.
  /// @return `OkStatus()` on success, or an error if the payload is invalid/corrupted.
  [[nodiscard]] virtual Status DeserializeState(std::span<const uint8_t> data,
                                                StateBuffer& state) noexcept {
    (void)data;
    (void)state;
    return OkStatus();
  }
};

}  // namespace svpp::sim
