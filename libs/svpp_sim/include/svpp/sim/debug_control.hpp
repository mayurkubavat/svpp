// =============================================================================
// svpp/sim/debug_control.hpp — Interactive Debug, Force/Release/Deposit & Breakpoints
// =============================================================================

/// @file debug_control.hpp
/// @brief Interactive debugging primitives for `svpp::sim::Kernel`: breakpoints,
///        signal watchpoints, stop events, force/release metadata, and IEEE 1800
///        §21.6 plusarg matching.
///
/// Provides structured interactive debugging primitives:
/// - **Signal Control (IEEE 1800-2023 §10.6.2):** force, release, and deposit
///   introspection records (`ActiveForceInfo`).
/// - **Breakpoint & Watchpoint Engine (`DebugController`):** source-line
///   breakpoints, timestamp breakpoints, and conditional signal watchpoints
///   emitting structured `StopEvent` results.
/// - **Plusargs (`$test$plusargs` / `$value$plusargs`, IEEE 1800 §21.6):**
///   pure C++23 prefix matching and `%d`/`%u`/`%h`/`%x`/`%o`/`%b`/`%s` parsing.

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim {

/// @brief Kind of interactive breakpoint registered in `DebugController`.
enum class BreakpointKind : uint8_t {
  kLine,   ///< Source `file:line` statement breakpoint.
  kTime,   ///< Exact simulation timestamp breakpoint.
  kWatch,  ///< Signal value-change or predicate watchpoint.
};

/// @brief Returns the canonical lowercase string name of a `BreakpointKind`.
/// @param kind Breakpoint kind enumerator.
/// @return Canonical string view (`"line"`, `"time"`, or `"watch"`).
[[nodiscard]] std::string_view BreakpointKindName(BreakpointKind kind) noexcept;

/// @brief Comparison predicate for conditional signal watchpoints.
enum class WatchPredicateKind : uint8_t {
  kAnyChange = 0,  ///< Trigger on any value change of the watched signal.
  kEqual,          ///< Trigger when the signal equals `match_value`.
  kNotEqual,       ///< Trigger when the signal does not equal `match_value`.
  kGreaterThan,    ///< Trigger when the signal is numerically greater than `match_value`.
  kLessThan,       ///< Trigger when the signal is numerically less than `match_value`.
  kHasX,           ///< Trigger when any bit of the signal is `X`.
  kHasZ,           ///< Trigger when any bit of the signal is `Z`.
  kCustom,         ///< Trigger when `custom_watch_pred(new_val, state)` returns true.
};

/// @brief Metadata and predicate configuration for a single registered breakpoint or watchpoint.
struct BreakpointInfo {
  uint32_t id = 0;                              ///< Unique 1-based breakpoint identifier.
  BreakpointKind kind = BreakpointKind::kLine;  ///< Breakpoint category.
  bool enabled = true;                          ///< True when the breakpoint is active.
  uint64_t hit_count = 0;                       ///< Total number of times this breakpoint fired.
  // Kind-specific fields:
  std::string file;          ///< Target source file (basename or full path) for `kLine`.
  uint32_t line = 0;         ///< 1-based target source line number for `kLine`.
  uint64_t target_time = 0;  ///< Target simulation timestamp for `kTime`.
  SignalId signal = SignalId::Invalid();  ///< Watched runtime signal identifier for `kWatch`.
  std::string signal_path;                ///< Hierarchical path of the watched signal for `kWatch`.
  std::optional<Logic4> match_value;      ///< Optional comparison operand for `kWatch` predicates.
  WatchPredicateKind watch_pred =
      WatchPredicateKind::kAnyChange;  ///< Predicate evaluated on signal transitions for `kWatch`.
  std::function<bool(const Logic4&, const StateBuffer&)>
      custom_watch_pred;  ///< Custom predicate callback for `WatchPredicateKind::kCustom`.
  std::function<bool(const StateBuffer&)>
      custom_line_pred;  ///< Optional state predicate guarding a `kLine` breakpoint.
};

/// @brief Reason why a `Kernel` execution call paused or terminated.
enum class StopReason : uint8_t {
  kNone,            ///< Simulation has not stopped (initial/default value).
  kFinished,        ///< Simulation executed `$finish`.
  kStopped,         ///< Simulation terminated via `$stop` in batch/non-interactive mode.
  kDebugStop,       ///< Simulation paused via `$stop` in interactive/stepped debug mode.
  kEventExhausted,  ///< Event queues became empty.
  kTimeLimit,       ///< Reached configured `max_time` or `RunUntil` / `RunFor` horizon.
  kExternalStop,    ///< Halted via `RequestStop()` or `RunOptions::stop_flag`.
  kStepComplete,    ///< Completed requested `StepTime()` or `StepDelta()` count.
  kBreakpointLine,  ///< Hit an enabled source-line breakpoint.
  kBreakpointTime,  ///< Hit an enabled simulation-time breakpoint.
  kWatchpoint,      ///< Hit an enabled signal watchpoint.
};

/// @brief Returns the canonical lowercase string name of a `StopReason`.
/// @param reason Stop reason enumerator.
/// @return Canonical string name describing @p reason.
[[nodiscard]] std::string_view StopReasonName(StopReason reason) noexcept;

/// @brief Structured diagnostic describing why and where `Kernel` stopped.
struct StopEvent {
  StopReason reason = StopReason::kNone;  ///< Category of stop condition.
  uint32_t breakpoint_id = 0;             ///< Firing breakpoint/watchpoint ID (`0` if none).
  uint64_t time = 0;                      ///< Simulation timestamp at stop.
  uint32_t delta = 0;                     ///< Delta-cycle index at stop.
  std::string location;                   ///< `"file:line"` when stopped at a line breakpoint.
  std::string signal_path;                ///< Signal path when stopped at a watchpoint.
  std::string detail;                     ///< Human-readable stop summary.
};

/// @brief Snapshot of a signal currently overridden by an active `force` statement.
struct ActiveForceInfo {
  SignalId id = SignalId::Invalid();  ///< Forced runtime signal identifier.
  std::string path;                   ///< Hierarchical signal path.
  std::string value;                  ///< Formatted 4-state forced value string.
};

/// @brief Manages line breakpoints, time breakpoints, and signal watchpoints for a `Kernel`.
class DebugController {
 public:
  /// @brief Default constructor creating an empty breakpoint controller.
  DebugController() = default;

  /// @brief Adds an unconditional source-line breakpoint.
  /// @param file Target file basename or full path.
  /// @param line 1-based target line number.
  /// @return Newly assigned 1-based breakpoint identifier.
  [[nodiscard]] uint32_t AddLineBreakpoint(std::string file, uint32_t line);

  /// @brief Adds a conditional source-line breakpoint guarded by @p predicate.
  /// @param file Target file basename or full path.
  /// @param line 1-based target line number.
  /// @param predicate Callback returning true when the breakpoint should stop execution.
  /// @return Newly assigned 1-based breakpoint identifier.
  [[nodiscard]] uint32_t AddConditionalLineBreakpoint(
      std::string file, uint32_t line, std::function<bool(const StateBuffer&)> predicate);

  /// @brief Adds a simulation timestamp breakpoint.
  /// @param time Exact simulation timestamp at which to stop.
  /// @return Newly assigned 1-based breakpoint identifier.
  [[nodiscard]] uint32_t AddTimeBreakpoint(uint64_t time);

  /// @brief Adds a signal watchpoint on @p signal_path.
  /// @param design Elaborated design used to resolve @p signal_path.
  /// @param signal_path Hierarchical path of the signal to watch.
  /// @param match_value Optional target value; if set, stops only when the signal equals it.
  /// @return Newly assigned 1-based watchpoint identifier, or an error if @p signal_path is
  /// unknown.
  [[nodiscard]] Result<uint32_t> AddWatchpoint(const ir::SimDesign& design,
                                               std::string_view signal_path,
                                               std::optional<Logic4> match_value = std::nullopt);

  /// @brief Adds a conditional signal watchpoint using a `WatchPredicateKind` predicate.
  /// @param design Elaborated design used to resolve @p signal_path.
  /// @param signal_path Hierarchical path of the signal to watch.
  /// @param predicate Comparison or custom predicate kind.
  /// @param target_value Optional comparison operand for relational predicates.
  /// @param custom_pred Optional custom predicate callback used when @p predicate is `kCustom`.
  /// @return Newly assigned 1-based watchpoint identifier, or an error if @p signal_path is
  /// unknown.
  [[nodiscard]] Result<uint32_t> AddConditionalWatchpoint(
      const ir::SimDesign& design, std::string_view signal_path, WatchPredicateKind predicate,
      std::optional<Logic4> target_value = std::nullopt,
      std::function<bool(const Logic4&, const StateBuffer&)> custom_pred = {});

  /// @brief Enables or disables a breakpoint or watchpoint by ID.
  /// @param id Breakpoint identifier.
  /// @param enabled New enabled state.
  /// @return True if @p id was found and updated.
  bool SetEnabled(uint32_t id, bool enabled) noexcept;

  /// @brief Removes a breakpoint or watchpoint by ID.
  /// @param id Breakpoint identifier.
  /// @return True if @p id was found and removed.
  bool Remove(uint32_t id) noexcept;

  /// @brief Removes all registered breakpoints and watchpoints.
  void Clear() noexcept;

  /// @brief Returns all registered breakpoints and watchpoints.
  /// @return Const reference to the internal `BreakpointInfo` list.
  [[nodiscard]] const std::vector<BreakpointInfo>& Breakpoints() const noexcept {
    return breakpoints_;
  }

  /// @brief Returns true if at least one registered breakpoint or watchpoint is enabled.
  /// @return True when any breakpoint or watchpoint is currently enabled.
  [[nodiscard]] bool HasActiveBreakpoints() const noexcept;

  /// @brief Checks whether executing a statement at @p loc hits an enabled line breakpoint.
  /// @param design Elaborated design used to resolve `loc.file_id`.
  /// @param loc Source location of the executing statement.
  /// @param time Current simulation timestamp.
  /// @param delta Current delta-cycle index.
  /// @param state Optional live state buffer passed to conditional line predicates.
  /// @return Populated `StopEvent` if a line breakpoint fired, or `std::nullopt`.
  [[nodiscard]] std::optional<StopEvent> CheckLineHit(const ir::SimDesign& design, SourceLoc loc,
                                                      uint64_t time, uint32_t delta,
                                                      const StateBuffer* state = nullptr);

  /// @brief Checks whether a signal transition hits an enabled watchpoint.
  /// @param sig Signal identifier that changed.
  /// @param new_val New 4-state value committed to @p sig.
  /// @param time Current simulation timestamp.
  /// @param delta Current delta-cycle index.
  /// @param state Optional live state buffer passed to custom watchpoint predicates.
  /// @return Populated `StopEvent` if a watchpoint fired, or `std::nullopt`.
  [[nodiscard]] std::optional<StopEvent> CheckWatchHit(SignalId sig, const Logic4& new_val,
                                                       uint64_t time, uint32_t delta,
                                                       const StateBuffer* state = nullptr);

  /// @brief Returns the earliest enabled time breakpoint strictly greater than @p after_time.
  /// @param after_time Exclusive lower bound timestamp.
  /// @return Next scheduled time breakpoint timestamp, or `std::nullopt` if none exist.
  [[nodiscard]] std::optional<uint64_t> NextTimeBreakpoint(uint64_t after_time) const noexcept;

  /// @brief Checks whether reaching @p cur_time hits an enabled time breakpoint that has not yet
  ///        fired at @p cur_time.
  /// @param cur_time Current simulation timestamp.
  /// @param delta Current delta-cycle index.
  /// @return Populated `StopEvent` if a time breakpoint fired, or `std::nullopt`.
  [[nodiscard]] std::optional<StopEvent> CheckTimeHit(uint64_t cur_time, uint32_t delta);

  /// @brief Clears deduplication state tracking the last fired time breakpoint.
  void ResetTimeHitState() noexcept { last_fired_time_bp_time_.reset(); }

 private:
  std::vector<BreakpointInfo> breakpoints_;
  uint32_t next_id_ = 1;
  std::optional<uint64_t> last_fired_time_bp_time_;
};

/// @brief Evaluates IEEE 1800-2023 §21.6 `$test$plusargs(prefix)` against @p plusargs.
/// @param plusargs Plusarg strings stored without the leading `'+'`.
/// @param prefix Prefix to match against each plusarg entry.
/// @return True if any entry in @p plusargs begins with @p prefix.
[[nodiscard]] bool MatchTestPlusarg(const std::vector<std::string>& plusargs,
                                    std::string_view prefix) noexcept;

/// @brief Parsed value returned by IEEE 1800-2023 §21.6 `$value$plusargs(fmt, var)` matching.
struct ParsedPlusargValue {
  bool is_string = false;                ///< True if the format specifier parsed a string (`%s`).
  bool is_real = false;                  ///< True if the format specifier parsed a real value.
  double real_val = 0.0;                 ///< Parsed floating-point value when `is_real` is true.
  Logic4 bits = Logic4::Zero(32, true);  ///< Parsed integral 4-state value for integer formats.
  std::string str;                       ///< Parsed string value when `is_string` is true.
};

/// @brief Evaluates IEEE 1800-2023 §21.6 `$value$plusargs(fmt_str, var)` against @p plusargs.
/// @param plusargs Plusarg strings stored without the leading `'+'`.
/// @param fmt_str Plusarg format string containing a conversion specifier (`%d`, `%u`, `%h`,
///                `%x`, `%o`, `%b`, `%s`, or real format).
/// @param dest_width Bit-width of the destination integral variable.
/// @param dest_signed True if the destination integral variable is signed.
/// @return Parsed `ParsedPlusargValue` if a matching plusarg was found, or `std::nullopt`.
[[nodiscard]] std::optional<ParsedPlusargValue> MatchValuePlusarg(
    const std::vector<std::string>& plusargs, std::string_view fmt_str, uint32_t dest_width,
    bool dest_signed);

}  // namespace svpp::sim
