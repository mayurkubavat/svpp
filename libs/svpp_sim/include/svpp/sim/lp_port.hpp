// =============================================================================
// svpp/sim/lp_port.hpp — Pure Abstract IEEE 1801 UPF Low-Power Port
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_sim` compiles with `-fno-exceptions -fno-rtti` and MUST remain 100% free
// of third-party low-power, Tcl, and SystemC headers/libraries (`systemc-lp`,
// `libtcl`, `SystemC`, `uvm-systemc`, `Boost`).
//
// This header defines the strict hexagonal port (`sim::PowerIntentEngine`) that
// `Kernel` calls across its IEEE 1800-2023 §4.4 execution lifecycle:
//
//   Kernel::Run()
//     ├── OnElaborate(design, state)            -- bind SV regs/arrays/nets + static UPF lint
//     ├── OnPostDelta(time, delta, state, chg)  -- evaluate switches/iso/ret/simstate after commits
//     ├── OnPreTimestep(time, state, chg)       -- quiescent PST/shifter/SRAM checks + coverage
//     └── OnPostStop(state)                     -- flush UCIS XML / finalize power telemetry
//
// Concrete leaf adapters (such as `libs/svpp_lp`, backed by Accellera
// `systemc-lp`) implement this interface with `-fexceptions -frtti`, catch ALL
// exceptions (`std::exception`, `std::string`, `const char*`, `...`) at the
// boundary, and translate them into `svpp::Status` / `svpp::Result<T>`.
//
// IEEE 1801 (UPF 3.1) Clauses Covered by This Seam:
//   * §4.1  Power Domains & Supply Networks (`create_power_domain`, `create_supply_net/port/set`)
//   * §4.3  Power Switches & Ack Delays (`create_power_switch`)
//   * §4.4  Isolation Strategies (`set_isolation`, `clamp_value = 0|1|z|latch`)
//   * §4.5  Retention Strategies (`set_retention`, `set_retention_control`, save/restore/hazard)
//   * §4.6  Power State Tables & Transitions (`create_pst`, `add_pst_state`, `add_power_state`)
//   * §6.2  Simstate Corruption (`NORMAL`, `CORRUPT`, `CORRUPT_ON_ACTIVITY`,
//           `CORRUPT_STATE_ON_CHANGE`) with native 4-state `Logic4` `X` & 2-state policies
//   * §7    HDL `package UPF;` Supply Control (`supply_on`, `supply_off`, `supply_partial_on`,
//           `query_supply`, `get_domain_simstate`)
// =============================================================================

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

/// Corruption policy applied to non-retained state on domain power collapse.
/// Extends `systemc-lp`'s 2-state policies with native IEEE 1801 4-state `X`.
enum class LpCorruptPolicy : uint8_t {
  kX = 0,     ///< Native 4-state IEEE 1801 `X` corruption (default for SV RTL)
  kFlip,      ///< Bitwise invert current value (`~cur`)
  kScramble,  ///< Deterministic SplitMix64 PRNG scramble from `seed ^ hash ^ epoch`
  kJitter,    ///< Re-scramble on every active clock/timestep while OFF
  kZero,      ///< Force all bits to `0`
  kOne,       ///< Force all bits to `1`
};

/// Static UPF sign-off lint severity (`--lp-lint=off|warn|error`).
enum class LpLintMode : uint8_t {
  kOff = 0,
  kWarn,
  kError,
};

/// IEEE 1801 §6.2 domain simulation state.
enum class LpSimState : uint8_t {
  kNormal = 0,
  kCorrupt = 1,
  kCorruptOnActivity = 2,
  kCorruptStateOnChange = 3,
};

/// Category of runtime UPF power-network event emitted into `WaveDb` and `RunResult`.
enum class LpDomainEventKind : uint8_t {
  kEnterCorrupt = 0,
  kExitCorrupt,
  kRetentionSave,
  kRetentionRestore,
  kRetentionHazard,
  kIsoAssert,
  kIsoDeassert,
  kSramDisturb,
  kSupplyChange,
  kLevelShifterViolation,
  kCrossDomainViolation,
  kPstViolation,
  kCheckerViolation,
};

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

/// Structured UPF power-domain event emitted to `PhaseHook`, `WaveDb`, `FindXOrigin`, and MCP.
struct PowerDomainEvent {
  uint64_t time = 0;
  uint32_t delta = 0;
  std::string domain;
  LpDomainEventKind kind = LpDomainEventKind::kEnterCorrupt;
  std::string switch_name;
  std::string detail;
  std::vector<SignalId> affected_signals;
  std::vector<std::string> affected_paths;
};

/// Structured Power State Table (PST) state transition event emitted at quiescent timesteps.
struct PstTransitionEvent {
  uint64_t time = 0;
  std::string pst_name;
  std::string from_state;
  std::string to_state;
  bool is_legal = true;
};

/// Per-domain snapshot included in `PowerSummaryReport` (CLI / MCP `power_summary`).
struct PowerDomainSummary {
  std::string name;
  std::string primary_power_net;
  std::string primary_ground_net;
  std::string simstate = "NORMAL";
  std::string active_power_state;
  bool iso_asserted = false;
  bool retention_valid = false;
  uint64_t collapse_count = 0;
};

/// Per-PST snapshot included in `PowerSummaryReport`.
struct PstSummary {
  std::string name;
  std::string active_state;
  bool is_legal = true;
  std::vector<std::string> legal_states;
};

/// Level-shifter strategy summary (`set_level_shifter`).
struct LevelShifterSummary {
  std::string name;
  std::string domain;
  std::string rule;
  double threshold_v = 0.05;
  size_t bound_signal_count = 0;
};

/// Library cell mapping summary (`map_power_switch`, `map_isolation_cell`, `map_retention_cell`).
struct CellMappingSummary {
  std::string kind;  ///< `"power_switch"`, `"isolation_cell"`, or `"retention_cell"`
  std::string strategy_name;
  std::string domain;
  std::vector<std::string> lib_cells;
  bool resolved = false;
};

/// Power-aware checker binding summary (`bind_checker`).
struct BoundCheckerSummary {
  std::string instance_name;
  std::string checker_module;
  std::string target_scope;
  std::string domain;
  size_t eval_count = 0;
  size_t violation_count = 0;
};

/// Runtime sample passed to a `bind_checker` power-aware monitor/assertion callback.
struct LpCheckerSample {
  uint64_t time = 0;
  uint32_t delta = 0;
  std::string instance_name;
  std::string checker_module;
  std::string domain;
  LpSimState domain_simstate = LpSimState::kNormal;
  bool iso_asserted = false;
  bool retention_valid = false;
  std::vector<std::pair<std::string, Logic4>> port_values;
};

/// Callback invoked for a UPF `bind_checker -module <name>` instance; return a non-empty string
/// to report a power-aware assertion/monitor violation (`kCheckerViolation`).
using LpCheckerCallback = std::function<std::optional<std::string>(const LpCheckerSample&)>;

/// Complete structured low-power telemetry report returned by `PowerIntentEngine::Summary()`.
struct PowerSummaryReport {
  bool enabled = false;
  std::string upf_source;
  std::string corrupt_policy;
  uint64_t seed = 1;
  size_t lint_count = 0;
  std::vector<std::string> lint_findings;
  std::vector<PowerDomainSummary> domains;
  std::vector<PstSummary> psts;
  std::vector<LevelShifterSummary> level_shifters;
  std::vector<CellMappingSummary> cell_mappings;
  std::vector<BoundCheckerSummary> bound_checkers;
  std::vector<PowerDomainEvent> events;
  std::vector<PstTransitionEvent> pst_transitions;
};

/// Configuration bundle used by composition roots (`apps/svpp`, `svpp_mcp`, tests) to instantiate
/// `libs/svpp_lp` without pulling third-party LP headers into core libraries.
struct LpOptions {
  std::filesystem::path upf_path;
  std::string upf_inline;
  LpLintMode lint_mode = LpLintMode::kOff;
  LpCorruptPolicy corrupt_policy = LpCorruptPolicy::kX;
  uint64_t seed = 1;
  std::filesystem::path ucis_out;
  /// When `true`, binds onto the process-global `sc_lp::sclp_simcontext::instance()` so SystemC,
  /// UVM-SystemC RAL, TLM-2.0 DMI guards, and SV RTL share one live UPF power network.
  bool use_global_simcontext = false;
};

/// Pure abstract `noexcept` IEEE 1801 UPF low-power engine port injected into `sim::Kernel`.
class PowerIntentEngine {
 public:
  virtual ~PowerIntentEngine() = default;

  /// Returns the active low-power backend identifier (e.g., `"systemc-lp:upf3.1"`).
  [[nodiscard]] virtual std::string_view BackendName() const noexcept = 0;

  /// Elaborates UPF intent against `design`, binds SV regs/arrays/nets onto `state`,
  /// applies initial power states/isolation clamps, and runs static UPF lint if configured.
  [[nodiscard]] virtual Status OnElaborate(const ir::SimDesign& design,
                                           StateBuffer& state) noexcept = 0;

  /// Evaluates power switches, isolation clamps, retention controls, domain simstate
  /// transitions, and SRAM arrays after delta-cycle signal commits.
  /// Appends any `SignalId`s mutated by corruption, clamping, retention, or switch acks into
  /// `changed_signals` so `Kernel` wakes downstream SV fanout deterministically.
  [[nodiscard]] virtual Status OnPostDelta(uint64_t time, uint32_t delta, StateBuffer& state,
                                           std::vector<SignalId>& changed_signals) noexcept = 0;

  /// Performs quiescent pre-timestep PST legality, transition checks, jitter updates,
  /// and dual-rail SRAM checks before advancing simulation time.
  [[nodiscard]] virtual Status OnPreTimestep(uint64_t time, StateBuffer& state,
                                             std::vector<SignalId>& changed_signals) noexcept = 0;

  /// Finalizes power verification at simulation stop (e.g., writes UCIS coverage if enabled).
  [[nodiscard]] virtual Status OnPostStop(StateBuffer& state) noexcept = 0;

  /// Queries a power domain's current IEEE 1801 simstate.
  [[nodiscard]] virtual LpSimState QueryDomainSimstate(std::string_view domain) const noexcept = 0;

  /// Queries the active state name of PST `pst` (or first PST if empty).
  [[nodiscard]] virtual std::string QueryActivePst(std::string_view pst = "") const noexcept = 0;

  /// Returns the UPF power domain owning hierarchical signal path `hier_path` (if any).
  [[nodiscard]] virtual std::optional<std::string> DomainForSignal(
      std::string_view hier_path) const noexcept = 0;

  /// Builds a complete structured summary of domains, PSTs, lint findings, and events.
  [[nodiscard]] virtual PowerSummaryReport Summary() const noexcept = 0;

  /// Drains newly recorded `PowerDomainEvent`s since the previous drain call.
  [[nodiscard]] virtual std::vector<PowerDomainEvent> DrainPendingEvents() noexcept = 0;

  /// Drains newly recorded `PstTransitionEvent`s since the previous drain call.
  [[nodiscard]] virtual std::vector<PstTransitionEvent> DrainPendingPstTransitions() noexcept = 0;

  // --- IEEE 1801 `package UPF;` Supply Control & Query Seam (DPI-C) ---

  [[nodiscard]] virtual bool SupplyOn(std::string_view net_or_port, double voltage_v) noexcept = 0;
  [[nodiscard]] virtual bool SupplyOff(std::string_view net_or_port) noexcept = 0;
  [[nodiscard]] virtual bool SupplyPartialOn(std::string_view net_or_port,
                                             double voltage_v) noexcept = 0;
  [[nodiscard]] virtual bool SupplyUndetermined(std::string_view net_or_port) noexcept {
    (void)net_or_port;
    return false;
  }
  [[nodiscard]] virtual bool SupplyExists(std::string_view net_or_port) const noexcept {
    (void)net_or_port;
    return false;
  }
  [[nodiscard]] virtual int GetSupplyState(std::string_view net_or_port) const noexcept = 0;
  [[nodiscard]] virtual double GetSupplyVoltage(std::string_view net_or_port) const noexcept = 0;
  [[nodiscard]] virtual int GetDomainSimstateInt(std::string_view domain) const noexcept = 0;
  [[nodiscard]] virtual bool BindRuntimeChecker(std::string_view instance_name,
                                                std::string_view checker_module,
                                                std::string_view target_scope) noexcept {
    (void)instance_name;
    (void)checker_module;
    (void)target_scope;
    return false;
  }

  /// Registers a power-aware assertion/monitor hook for UPF `bind_checker -module <name>`.
  virtual void RegisterBindCheckerHook(
      std::string_view checker_module,
      LpCheckerCallback callback) noexcept {  // NOLINT(performance-unnecessary-value-param)
    (void)checker_module;
    (void)callback;
  }

  /// Serializes live UPF power domain, supply net, switch, isolation, retention, and PST state
  /// for deterministic checkpoint/restart.
  [[nodiscard]] virtual Result<std::vector<uint8_t>> SerializeState() const noexcept {
    return std::vector<uint8_t>{};
  }

  /// Restores UPF runtime state from a previously serialized checkpoint blob.
  [[nodiscard]] virtual Status DeserializeState(std::span<const uint8_t> data,
                                                StateBuffer& state) noexcept {
    (void)data;
    (void)state;
    return OkStatus();
  }
};

}  // namespace svpp::sim
