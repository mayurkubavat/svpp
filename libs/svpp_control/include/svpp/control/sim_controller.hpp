// =============================================================================
// svpp/control/sim_controller.hpp — Pure-C++23 Simulation Control & Wave Dump
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Provides the Tcl-free, HTTP-free, `-fno-exceptions -fno-rtti` runtime control
// facade shared across:
//   - Interactive simulation console (`sv++ -i`)
//   - Optional embedded Tcl scripting engine (`libs/svpp_tcl`)
//   - MCP `sim_script` tool (`libs/svpp_mcp`)
//
// Two cooperating primitives live here:
//   1. `WaveDumpManager` — multi-database `svpp::sim::PhaseHook` fan-out managing
//      named live `.fst` and `.vcd` dump sessions with lazy header open, mid-run
//      initial-state seeding, enable/disable gating, flush, and close.
//   2. `SimController` — canonical simulation control commands (time-unit run,
//      step/delta, scope navigation, multi-radix signal inspection, timed
//      force/deposit/release, breakpoint stop-action trampoline, hierarchy/driver
//      introspection, checkpoints, coverage, power, SDF/tfile, and line scripting).
// =============================================================================

/// @file sim_controller.hpp
/// @brief Pure-C++23 simulation control facade (`svpp::control::SimController`)
///        and multi-database live waveform manager (`svpp::control::WaveDumpManager`).

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/debug_control.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/vcd.hpp"
#include "svpp/wavedb/fst.hpp"
#include "svpp/wavedb/wavedb.hpp"

/// @brief Pure-C++23 simulation control, dynamic waveform dump, and scripting facade.
namespace svpp::control {

/// @brief Output format for a managed waveform dump database.
enum class DumpFormat : uint8_t {
  kFst = 0,  ///< Compressed binary Fast Signal Trace (`.fst`).
  kVcd = 1,  ///< IEEE 1800-2023 §21.7 Value Change Dump (`.vcd`).
};

/// @brief Returns the canonical lowercase string name of a `DumpFormat`.
/// @param fmt Dump format enumerator.
/// @return `"fst"` or `"vcd"`.
[[nodiscard]] std::string_view DumpFormatName(DumpFormat fmt) noexcept;

/// @brief Formatting radix for signal inspection (`get` / `examine` / `value`).
enum class SignalRadix : uint8_t {
  kDefault = 0,  ///< Native SystemVerilog 4-state literal formatting.
  kHex,          ///< Hexadecimal digits (4 bits per digit, preserving `x`/`z`).
  kBin,          ///< Binary digits (`0`/`1`/`x`/`z`, MSB first).
  kOct,          ///< Octal digits (3 bits per digit).
  kDec,          ///< Decimal honoring signal signedness (falls back to `x`/`z` when unknown).
  kSigned,       ///< Signed two's-complement decimal regardless of signal signedness.
  kUnsigned,     ///< Unsigned decimal integer.
  kAscii,        ///< Packed ASCII byte string (8 bits per character).
};

/// @brief Parses a radix string (`hex`, `bin`, `oct`, `dec`, `signed`, `unsigned`, `ascii`,
///        `default`).
/// @param raw Case-insensitive radix name (also accepts single-letter aliases `h`/`b`/`o`/`d`/
///            `s`/`u`/`a`).
/// @return Parsed `SignalRadix`, or `ErrorCode::kInvalidOption` if unrecognized.
[[nodiscard]] Result<SignalRadix> ParseSignalRadix(std::string_view raw);

/// @brief Formats a 4-state `Logic4` vector in the requested display @p radix.
/// @param val 4-state value to format.
/// @param radix Target display radix.
/// @return Formatted string representation.
[[nodiscard]] std::string FormatLogic4Radix(const Logic4& val, SignalRadix radix);

/// @brief Parses a simulation time string with optional unit suffix (`fs`, `ps`, `ns`, `us`, `ms`,
///        `s`) into simulator precision ticks.
/// @param raw Time literal text (e.g. `"100"`, `"100ns"`, `"2.5 us"`).
/// @param ts Design timescale metadata supplying `unit_exp` and `precision_exp`.
/// @return Simulation time in precision ticks, or `ErrorCode::kInvalidOption` on invalid syntax or
///         overflow.
[[nodiscard]] Result<uint64_t> ParseSimTimeTicks(std::string_view raw, ir::TimescaleInfo ts);

/// @brief Formats a simulator tick count using the design's timescale precision unit.
/// @param ticks Simulation timestamp in precision ticks.
/// @param ts Design timescale metadata.
/// @return Human-readable timestamp string (e.g. `"100ns"` or `"50ps"`).
[[nodiscard]] std::string FormatSimTimeTicks(uint64_t ticks, ir::TimescaleInfo ts);

/// @brief Parses a 4-state signal value literal (`4'hA`, `'1`, `0x10`, `1'bx`, `x`, `z`, decimal).
/// @param raw Value literal string.
/// @param width Target bit width.
/// @param is_signed Signedness of the target signal.
/// @return Resized `Logic4` value, or `ErrorCode::kInvalidOption` on parse failure.
[[nodiscard]] Result<Logic4> ParseSignalValue(std::string_view raw, uint32_t width, bool is_signed);

/// @brief Explicit lifecycle state of a managed waveform dump database.
enum class DbState : uint8_t {
  kPending = 0,    ///< Registered; file header not yet materialized on disk.
  kStreaming = 1,  ///< Materialized on disk and actively recording transitions.
  kPaused = 2,     ///< Transition recording paused (before or after materialization).
  kClosed = 3,     ///< Terminal state; writer closed and rejects further operations.
};

/// @brief Summary descriptor for one active waveform dump database.
struct DumpDatabaseInfo {
  std::string name;                      ///< Logical database handle name.
  std::filesystem::path path;            ///< Destination `.fst` or `.vcd` file path.
  DumpFormat format = DumpFormat::kFst;  ///< Active output file format.
  DbState state = DbState::kPending;     ///< Current database lifecycle state.
  bool is_default = false;               ///< True when this database is the default probe target.
  bool opened = false;                   ///< True once file headers have been written to disk.
  bool enabled = true;                   ///< True when transition recording is currently enabled.
  uint64_t bytes_written = 0;            ///< Cumulative bytes written to disk.
  size_t probe_count = 0;                ///< Number of probe rules attached to this database.
};

/// @brief Multi-database live `svpp::sim::PhaseHook` fan-out managing dynamic `.fst`/`.vcd` dumps.
class WaveDumpManager final : public sim::PhaseHook {
 public:
  /// @brief Constructs a dump manager bound to @p design with optional upstream @p chained hook.
  /// @param design Elaborated simulation design (must outlive this manager).
  /// @param chained Optional upstream `PhaseHook` receiving all forwarded events.
  explicit WaveDumpManager(const ir::SimDesign& design, sim::PhaseHook* chained = nullptr);

  /// @brief Detaches from any attached kernel and flushes/closes all open dump databases.
  ~WaveDumpManager() override;

  /// @brief Deleted copy constructor.
  WaveDumpManager(const WaveDumpManager&) = delete;

  /// @brief Deleted copy assignment operator.
  WaveDumpManager& operator=(const WaveDumpManager&) = delete;

  /// @brief Deleted move constructor.
  WaveDumpManager(WaveDumpManager&&) = delete;

  /// @brief Deleted move assignment operator.
  WaveDumpManager& operator=(WaveDumpManager&&) = delete;

  /// @brief Attaches this manager as @p kernel's `PhaseHook`, chaining any previously installed
  ///        hook and automatically restoring it on `Detach()` or destruction.
  /// @param kernel Live simulation kernel to observe.
  void Attach(sim::Kernel& kernel) noexcept;

  /// @brief Detaches this manager from the attached `Kernel`, restoring the prior `PhaseHook`.
  void Detach() noexcept;

  /// @brief Sets or replaces the upstream chained `PhaseHook` (ignores self-cycles).
  /// @param chained Non-owning pointer to chained hook, or `nullptr`.
  void SetChainedHook(sim::PhaseHook* chained) noexcept {
    if (chained == this) {
      return;
    }
    chained_ = chained;
  }

  /// @brief Registers an externally managed waveform file path (e.g. CLI `--vcd`/`--fst`) so
  ///        `OpenDatabase()` rejects colliding destination paths.
  /// @param path Externally owned waveform file path.
  void RegisterExternalPath(const std::filesystem::path& path);

  /// @brief Returns true if @p path collides with any currently open database or registered
  ///        external waveform output path.
  /// @param path Candidate waveform file path.
  /// @return True if @p path is already active.
  [[nodiscard]] bool HasActivePath(const std::filesystem::path& path) const;

  /// @brief Registers a new named waveform dump database (opened lazily on first run/flush).
  /// @param name Logical database identifier (auto-generated if empty).
  /// @param path Destination `.fst` or `.vcd` filesystem path.
  /// @param format Output format (`kFst` or `kVcd`).
  /// @param make_default True to make this database the default target for subsequent probes.
  /// @param limit_bytes Optional maximum output byte cap (`0` = unlimited).
  /// @return Canonical registered database name, or an error if duplicate/invalid.
  [[nodiscard]] Result<std::string> OpenDatabase(std::string name, std::filesystem::path path,
                                                 DumpFormat format, bool make_default = true,
                                                 uint64_t limit_bytes = 0);

  /// @brief Attaches a scope or signal probe rule to a named (or default) database.
  /// @param db_name Target database name (empty selects default database).
  /// @param target Hierarchical scope or signal path (empty selects entire design).
  /// @param depth Hierarchy traversal depth (`0` = unlimited).
  /// @param include_memories True to include unpacked memory arrays.
  /// @return `OkStatus()` on success, or an error if the database is unknown, closed, or already
  ///         materialized on disk.
  [[nodiscard]] Status AddProbe(std::string_view db_name, std::string target, uint32_t depth = 0,
                                bool include_memories = false);

  /// @brief Enables or disables transition recording on a named (or default) database.
  /// @param db_name Target database name (empty selects default database, `"*"` selects all).
  /// @param enabled True to record transitions; false to pause.
  /// @param current_time Current simulation timestamp.
  /// @param state Optional settled `StateBuffer` used to emit re-sync values when resuming.
  /// @return `OkStatus()` on success, or an error if the database is unknown.
  [[nodiscard]] Status SetEnabled(std::string_view db_name, bool enabled, uint64_t current_time,
                                  const StateBuffer* state = nullptr);

  /// @brief Opens any lazily-registered databases at @p current_time, seeding from @p state.
  /// @param current_time Current simulation timestamp.
  /// @param state Live `StateBuffer` providing initial values.
  /// @return `OkStatus()` on success, or the first I/O error encountered.
  [[nodiscard]] Status MaterializePending(uint64_t current_time, const StateBuffer& state);

  /// @brief Flushes buffered waveform output for a named (or default/`"*"`) database.
  /// @param db_name Target database name (empty = default, `"*"` = all).
  /// @return `OkStatus()` on success, or an I/O error.
  [[nodiscard]] Status FlushDatabase(std::string_view db_name);

  /// @brief Flushes and closes a named (or default) database.
  /// @param db_name Target database name (empty = default).
  /// @return `OkStatus()` on success, or an I/O error.
  [[nodiscard]] Status CloseDatabase(std::string_view db_name);

  /// @brief Flushes and closes all registered databases.
  /// @return `OkStatus()` on success, or the first I/O error encountered.
  [[nodiscard]] Status CloseAll();

  /// @brief Lists metadata for all registered waveform databases.
  /// @return Snapshot vector of `DumpDatabaseInfo`.
  [[nodiscard]] std::vector<DumpDatabaseInfo> ListDatabases() const;

  /// @brief Returns the name of the current default database, if any.
  /// @return Default database name or empty string.
  [[nodiscard]] std::string DefaultDatabaseName() const;

  /// @brief Forwards a committed signal change to all open enabled databases and `chained_`.
  /// @param time Simulation timestamp.
  /// @param delta Delta-cycle index.
  /// @param sig Changed signal ID.
  /// @param value Newly committed 4-state value.
  /// @param driver Writing process ID.
  void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                     ProcessId driver) override;

  /// @brief Forwards a committed array change to all open enabled databases and `chained_`.
  /// @param time Simulation timestamp.
  /// @param delta Delta-cycle index.
  /// @param arr Modified array ID.
  /// @param linear_idx Flattened element index.
  /// @param value Newly committed 4-state value.
  /// @param driver Writing process ID.
  void OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr, uint32_t linear_idx,
                          const Logic4& value, ProcessId driver) override;

  /// @brief Reports whether any managed waveform database is actively streaming or `chained_`
  ///        observes signal changes.
  /// @return True when at least one database is streaming or `chained_->WantsSignalChanges()`.
  [[nodiscard]] bool WantsSignalChanges() const noexcept override {
    return streaming_count_ > 0u || (chained_ != nullptr && chained_->WantsSignalChanges());
  }

  /// @brief Reports whether the optional upstream chained hook may mutate simulator state.
  /// @return True iff `chained_` is attached and may mutate simulator state; `false` otherwise.
  [[nodiscard]] bool MayMutateState() const noexcept override {
    return chained_ != nullptr && chained_->MayMutateState();
  }

  /// @brief Reports whether the optional upstream chained hook observes exact delta boundaries.
  /// @return True iff `chained_` is attached and wants delta events; `false` otherwise.
  [[nodiscard]] bool WantsDeltaEvents() const noexcept override {
    return chained_ != nullptr && chained_->WantsDeltaEvents();
  }

  /// @brief Reports whether the optional upstream chained hook requests branch decisions.
  /// @return True iff `chained_` is attached and wants branch decisions; `false` otherwise.
  [[nodiscard]] bool WantsBranchDecisions() const noexcept override {
    return chained_ != nullptr && chained_->WantsBranchDecisions();
  }

  /// @brief Forwards a branch decision event to `chained_`.
  /// @param decision Branch decision metadata.
  void OnBranchDecision(const sim::BranchDecision& decision) override;

  /// @brief Reports whether the optional upstream chained hook requests assertion events.
  /// @return True iff `chained_` is attached and wants assertion events; `false` otherwise.
  [[nodiscard]] bool WantsAssertionEvents() const noexcept override {
    return chained_ != nullptr && chained_->WantsAssertionEvents();
  }

  /// @brief Reports whether the optional upstream chained hook requests vacuous assertion events.
  /// @return True iff `chained_` is attached and wants vacuous assertion events; `false` otherwise.
  [[nodiscard]] bool WantsVacuousAssertionEvents() const noexcept override {
    return chained_ != nullptr && chained_->WantsVacuousAssertionEvents();
  }

  /// @brief Forwards an SVA assertion event to `chained_`.
  /// @param event Assertion event.
  void OnAssertionEvent(const sim::AssertionEvent& event) override;

  /// @brief Forwards an `illegal_bins` coverage hit to `chained_`.
  /// @param hit Illegal-bin hit metadata.
  void OnIllegalBinHit(const sim::IllegalBinHit& hit) override;

  /// @brief Forwards a UPF power-domain event to `chained_`.
  /// @param event Power-domain event.
  void OnPowerDomainEvent(const sim::PowerDomainEvent& event) override;

  /// @brief Forwards a UPF PST transition event to `chained_`.
  /// @param event PST transition event.
  void OnPstTransitionEvent(const sim::PstTransitionEvent& event) override;

  /// @brief Applies `$dump*` control events to active and pending databases and forwards to
  ///        `chained_`.
  /// @param event Dump control event.
  void OnDumpControl(const sim::DumpControlEvent& event) override;

  /// @brief Forwards a waveform transaction event to `chained_`.
  /// @param event Transaction event.
  void OnTransactionEvent(const sim::TransactionEvent& event) override;

  /// @brief Forwards Postponed-region notification to `chained_`.
  /// @param time Quiescent timestamp.
  /// @param state Settled `StateBuffer`.
  void OnPostponed(uint64_t time, const StateBuffer& state) override;

 private:
  struct DatabaseEntry;
  [[nodiscard]] Status OpenEntryNow(DatabaseEntry& entry, uint64_t current_time,
                                    const StateBuffer& state, const std::vector<Logic4>& init_vals);
  [[nodiscard]] DatabaseEntry* ResolveEntry(std::string_view db_name);
  void ApplyEnabled(DatabaseEntry& entry, bool enabled, uint64_t current_time,
                    const StateBuffer* state);
  void SetEntryState(DatabaseEntry& entry, DbState next) noexcept;
  void ResyncFstEntry(DatabaseEntry& entry, uint64_t current_time, const StateBuffer& state);

  const ir::SimDesign& design_;
  sim::Kernel* kernel_ = nullptr;
  sim::PhaseHook* chained_ = nullptr;
  std::vector<std::unique_ptr<DatabaseEntry>> entries_;
  size_t streaming_count_ = 0u;
  std::vector<std::string> external_paths_;
  std::string default_db_;
  uint32_t next_auto_id_ = 1;
};

/// @brief Access-control and filesystem sandbox policy enforced by `SimController`.
struct ControlPolicy {
  bool read_only = false;     ///< Disallow state-mutating commands (`force`, `deposit`, `release`,
                              ///< `restore`).
  bool allow_file_io = true;  ///< Allow host file I/O (`save`, `restore`, `wave`).
  std::filesystem::path allowed_io_root;  ///< Optional root confining all file I/O when non-empty.
};

/// @brief Mode for `SimController::ApplyForce`.
enum class ForceMode : uint8_t {
  kFreeze = 0,   ///< Continuous override (`force`) until released or cancelled.
  kDeposit = 1,  ///< One-shot value deposit (`deposit`) overwritten by next driver event.
};

/// @brief Action attached to a breakpoint or watchpoint in `SimController`.
struct StopAction {
  std::string script;          ///< Optional script snippet executed when the breakpoint triggers.
  std::string condition_expr;  ///< Optional condition evaluated safely outside `Kernel::Run()`.
  bool auto_continue = false;  ///< True to automatically resume running after executing `script`.
  uint64_t skip_count = 0;     ///< Number of initial hits to ignore before stopping/firing.
  uint64_t seen_hits = 0;      ///< Runtime counter of observed hits for `skip_count`.
};

/// @brief Callback invoked by `SimController::RunWithActions` or `StepTime` outside
///        `Kernel::Run()` when a breakpoint/watchpoint with an attached script triggers.
///
/// Setting `stop_requested` to `true` halts execution after the callback (e.g. script called
/// `quit` or `stop`); leaving it `false` allows `auto_continue` to resume.
using StopActionCallback =
    std::function<Status(uint32_t breakpoint_id, std::string_view script, bool& stop_requested)>;

/// @brief Callback invoked by `SimController::RunWithActions` or `StepTime` outside
///        `Kernel::Run()` to evaluate a `StopAction::condition_expr`.
///
/// Returning `false` suppresses the hit (does not increment `seen_hits` and does not invoke
/// `StopActionCallback`) and resumes execution automatically.
using StopConditionCallback =
    std::function<Result<bool>(uint32_t breakpoint_id, std::string_view expr)>;

/// @brief Result of inspecting a single signal via `SimController::GetSignal`.
struct SignalReadResult {
  std::string full_path;               ///< Canonical hierarchical path.
  uint32_t width = 1;                  ///< Bit width.
  bool is_signed = false;              ///< True for signed integral signals.
  bool is_forced = false;              ///< True when currently overridden by an active `force`.
  std::string formatted;               ///< Value formatted in the requested `SignalRadix`.
  Logic4 raw_value = Logic4::AllX(1);  ///< Raw 4-state value.
};

/// @brief Canonical pure-C++23 simulation controller shared by CLI REPL, Tcl engine, and MCP.
class SimController {
 public:
  /// @brief Constructs a controller bound to @p design, @p kernel, and @p dumps.
  /// @param design Elaborated simulation design (must outlive this controller).
  /// @param kernel Live simulation kernel (must outlive this controller).
  /// @param dumps Dynamic waveform dump manager (must outlive this controller).
  /// @param wavedb Optional in-memory `WaveDb` for interactive VCD/FST export.
  SimController(const ir::SimDesign& design, sim::Kernel& kernel, WaveDumpManager& dumps,
                wavedb::WaveDb* wavedb = nullptr);

  /// @brief Deleted copy constructor.
  SimController(const SimController&) = delete;

  /// @brief Deleted copy assignment operator.
  SimController& operator=(const SimController&) = delete;

  /// @brief Deleted move constructor.
  SimController(SimController&&) = delete;

  /// @brief Deleted move assignment operator.
  SimController& operator=(SimController&&) = delete;

  /// @brief Default destructor releasing the controller lifetime guard token.
  ~SimController() = default;

  /// @brief Returns the elaborated `SimDesign`.
  /// @return Const reference to `ir::SimDesign`.
  [[nodiscard]] const ir::SimDesign& Design() const noexcept { return design_; }

  /// @brief Returns mutable access to the live `Kernel`.
  /// @return Reference to `sim::Kernel`.
  [[nodiscard]] sim::Kernel& Kernel() noexcept { return kernel_; }

  /// @brief Returns mutable access to the `WaveDumpManager`.
  /// @return Reference to `WaveDumpManager`.
  [[nodiscard]] WaveDumpManager& Dumps() noexcept { return dumps_; }

  /// @brief Installs an access-control and filesystem sandbox policy.
  /// @param policy Policy settings governing state mutation and host file I/O.
  void SetPolicy(ControlPolicy policy) { policy_ = std::move(policy); }

  /// @brief Returns the currently active `ControlPolicy`.
  /// @return Const reference to the active `ControlPolicy`.
  [[nodiscard]] const ControlPolicy& Policy() const noexcept { return policy_; }

  /// @brief Validates @p path against the active `ControlPolicy` before host file I/O.
  /// @param path Candidate filesystem path.
  /// @param op Human-readable operation name for diagnostics (e.g. `"save"`, `"restore"`).
  /// @return `OkStatus()` if permitted, or an error status if denied or invalid.
  [[nodiscard]] Status ValidateIoPath(const std::filesystem::path& path, std::string_view op) const;

  /// @brief Saves a simulation checkpoint to @p path after enforcing `ValidateIoPath`.
  /// @param path Destination checkpoint file path.
  /// @return `OkStatus()` on success, or a policy/I/O error status.
  [[nodiscard]] Status SaveCheckpoint(const std::filesystem::path& path);

  /// @brief Restores a simulation checkpoint from @p path after enforcing `ControlPolicy`.
  ///
  /// Resets drained stdout offset, cancels pending timed forces, and closes active waveform dumps
  /// if simulation time moved backwards.
  ///
  /// @param path Source checkpoint file path.
  /// @return `OkStatus()` on success, or a policy/I/O error status.
  [[nodiscard]] Status RestoreCheckpoint(const std::filesystem::path& path);

  /// @brief Returns the current working hierarchical scope path (empty = design root).
  /// @return Current scope path string.
  [[nodiscard]] const std::string& CurrentScope() const noexcept { return current_scope_; }

  /// @brief Changes the current working scope (supports absolute, relative, `".."`, `"/"`).
  /// @param path Target scope path.
  /// @return New canonical current scope path, or an error if the scope does not exist.
  [[nodiscard]] Result<std::string> SetScope(std::string_view path);

  /// @brief Navigates one level up from the current working scope.
  /// @return New canonical current scope path.
  [[nodiscard]] std::string ScopeUp();

  /// @brief Resolves @p path relative to `CurrentScope()`, falling back to global lookup.
  /// @param path Relative or absolute hierarchical signal/scope path.
  /// @return Canonical hierarchical path.
  [[nodiscard]] std::string ResolvePath(std::string_view path) const;

  /// @brief Runs the simulation (all, relative duration, or absolute target) with non-re-entrant
  ///        stop-action and stop-condition callback execution.
  /// @param ticks Optional duration (when @p absolute is false) or target timestamp (when true).
  /// @param absolute True for `RunUntil(*ticks)`; false for `RunFor(*ticks)` or `Run()`.
  /// @param on_stop Optional callback invoked when a breakpoint with a `StopAction` script fires.
  /// @param eval_condition Optional callback evaluating `StopAction::condition_expr`.
  /// @return Final `RunResult` of the last executed slice, or an error status.
  [[nodiscard]] Result<sim::RunResult> RunWithActions(
      std::optional<uint64_t> ticks, bool absolute, const StopActionCallback& on_stop = {},
      const StopConditionCallback& eval_condition = {});

  /// @brief Steps @p count non-empty time slots while honoring stop conditions and actions.
  /// @param count Number of time steps.
  /// @param on_stop Optional stop-action callback.
  /// @param eval_condition Optional callback evaluating `StopAction::condition_expr`.
  /// @return `RunResult` after stepping.
  [[nodiscard]] Result<sim::RunResult> StepTime(uint64_t count = 1,
                                                const StopActionCallback& on_stop = {},
                                                const StopConditionCallback& eval_condition = {});

  /// @brief Steps @p count delta cycles.
  /// @param count Number of delta cycles.
  /// @return `RunResult` after stepping.
  [[nodiscard]] Result<sim::RunResult> StepDelta(uint64_t count = 1);

  /// @brief Reads and formats a signal value using @p radix.
  /// @param path Relative or absolute signal path.
  /// @param radix Output display radix.
  /// @return Structured `SignalReadResult`, or an error if @p path is unknown or protected.
  [[nodiscard]] Result<SignalReadResult> GetSignal(std::string_view path,
                                                   SignalRadix radix = SignalRadix::kDefault) const;

  /// @brief Forces or deposits a value onto a signal, with optional delayed apply/cancel/repeat.
  /// @param path Relative or absolute signal path.
  /// @param value_str 4-state literal string (`4'hA`, `1'bx`, decimal, etc.).
  /// @param mode `kFreeze` (`force`) or `kDeposit` (`deposit`).
  /// @param after_ticks Optional relative delay before applying the force/deposit.
  /// @param cancel_ticks Optional relative delay after apply before automatically releasing.
  /// @param repeat_ticks Optional repeat period for periodic re-application (`0` = one-shot).
  /// @return `OkStatus()` on success, or an error on invalid path/value/policy/overflow.
  [[nodiscard]] Status ApplyForce(std::string_view path, std::string_view value_str,
                                  ForceMode mode = ForceMode::kFreeze,
                                  std::optional<uint64_t> after_ticks = std::nullopt,
                                  std::optional<uint64_t> cancel_ticks = std::nullopt,
                                  std::optional<uint64_t> repeat_ticks = std::nullopt);

  /// @brief Releases any active force on @p path (or all user-visible forces when @p path is
  ///        `"*"`) and cancels pending timed forces on those targets.
  /// @param path Relative/absolute signal path or `"*"`.
  /// @return `OkStatus()` on success, or an error if @p path is unknown/protected or read-only.
  [[nodiscard]] Status Release(std::string_view path);

  /// @brief Registers a `StopAction` for an existing breakpoint/watchpoint @p bp_id.
  /// @param bp_id Breakpoint identifier returned by `Kernel::Debugger()`.
  /// @param action Action script, condition expression, auto-continue flag, and skip count.
  void SetStopAction(uint32_t bp_id, StopAction action);

  /// @brief Removes any registered `StopAction` for @p bp_id (called on breakpoint delete).
  /// @param bp_id Breakpoint identifier.
  void ClearStopAction(uint32_t bp_id);

  /// @brief Returns the `StopAction` registered for @p bp_id, or `nullptr`.
  /// @param bp_id Breakpoint identifier.
  /// @return Pointer to `StopAction` or `nullptr`.
  [[nodiscard]] const StopAction* GetStopAction(uint32_t bp_id) const noexcept;

  /// @brief Lists debug-visible scope paths matching @p glob (relative to `CurrentScope()` when
  ///        @p scoped is true).
  /// @param glob Wildcard pattern (`"*"` matches all).
  /// @param scoped True to restrict matches under `CurrentScope()`.
  /// @return Matching hierarchical scope paths.
  [[nodiscard]] std::vector<std::string> FindScopes(std::string_view glob = "*",
                                                    bool scoped = false) const;

  /// @brief Lists debug-visible signal paths matching @p glob (optionally restricted to
  ///        `CurrentScope()`).
  /// @param glob Wildcard pattern (`"*"` matches all).
  /// @param scoped True to restrict matches under `CurrentScope()`.
  /// @return Matching hierarchical signal paths.
  [[nodiscard]] std::vector<std::string> FindSignals(std::string_view glob = "*",
                                                     bool scoped = false) const;

  /// @brief Returns a human-readable description of a debug-visible scope, signal, or array.
  /// @param path Relative or absolute object path.
  /// @return Formatted description string, or an error if @p path does not exist or is protected.
  [[nodiscard]] Result<std::string> DescribeObject(std::string_view path) const;

  /// @brief Finalizes the simulation session by running SV `final` blocks, UPF post-stop hooks,
  ///        and flushing SV file/VCD buffers via `Kernel::FinishSession()`.
  /// @return Newly emitted stdout text from `final` blocks, or an error status.
  [[nodiscard]] Result<std::string> Finish();

  /// @brief Returns the latest captured `$display`/`$write` delta since the last drain.
  /// @param res `RunResult` containing cumulative `stdout_text`.
  /// @return Newly emitted stdout substring since previous call.
  [[nodiscard]] std::string DrainStdoutDelta(const sim::RunResult& res);

  /// @brief Returns the cumulative stdout byte offset already drained by `DrainStdoutDelta`.
  /// @return Drained stdout byte count.
  [[nodiscard]] size_t PrintedStdoutLen() const noexcept { return printed_stdout_len_; }

  /// @brief Restores the drained stdout byte offset (used across repeated script invocations).
  /// @param len Cumulative byte offset into `RunResult::stdout_text`.
  void SetPrintedStdoutLen(size_t len) noexcept { printed_stdout_len_ = len; }

  /// @brief Returns true if `RunWithActions`, `StepTime`, or `StepDelta` has executed the kernel.
  /// @return True after at least one kernel execution slice through this controller.
  [[nodiscard]] bool HasRun() const noexcept { return has_run_; }

  /// @brief Returns the most recent `RunResult` produced by `RunWithActions` or `Step*`.
  /// @return Const reference to the last `RunResult`.
  [[nodiscard]] const sim::RunResult& LastResult() const noexcept { return last_result_; }

  /// @brief Executes one built-in line-oriented control command (shared by `-i` REPL & MCP).
  /// @param line Single command line (`#` starts comment).
  /// @param out Output stream receiving command responses.
  /// @param quit_requested Set to `true` when `quit`/`exit` is executed.
  /// @return `OkStatus()` on success, or an error status on invalid syntax/execution failure.
  [[nodiscard]] Status ExecLineCommand(std::string_view line, std::ostream& out,
                                       bool& quit_requested);

  /// @brief Executes a multi-line script of built-in control commands (for MCP `sim_script`).
  /// @param script Newline- or semicolon-separated command lines.
  /// @param out Output stream receiving command output.
  /// @return `OkStatus()` on success, or the first command error.
  [[nodiscard]] Status ExecLineScript(std::string_view script, std::ostream& out);

 private:
  enum class StopDispatchOutcome : uint8_t {
    kStop = 0,
    kContinue = 1,
  };

  [[nodiscard]] Result<StopDispatchOutcome> DispatchStopAction(
      const sim::StopEvent& ev, const StopActionCallback& on_stop,
      const StopConditionCallback& eval_condition);
  void ScheduleCancelForce(SignalId sid, std::string resolved, uint64_t cancel_delay, uint64_t gen);
  void ScheduleRepeatForce(SignalId sid, std::string resolved, Logic4 val, ForceMode mode,
                           std::optional<uint64_t> cancel_ticks, uint64_t delay, uint64_t period,
                           uint64_t gen);
  void CancelAllScheduledForces() noexcept;

  const ir::SimDesign& design_;
  sim::Kernel& kernel_;
  WaveDumpManager& dumps_;
  wavedb::WaveDb* wavedb_ = nullptr;
  ControlPolicy policy_;
  std::string current_scope_;
  std::unordered_map<uint32_t, StopAction> stop_actions_;
  std::unordered_map<uint32_t, uint64_t> force_gen_;
  uint64_t next_force_gen_ = 1;
  sim::RunResult last_result_;
  size_t printed_stdout_len_ = 0;
  bool has_run_ = false;
  bool in_stop_action_ = false;
  std::shared_ptr<bool> alive_token_ = std::make_shared<bool>(true);
};

}  // namespace svpp::control
