// =============================================================================
// svpp/sim/debug_control.hpp — Interactive Debug, Force/Release/Deposit & Breakpoints
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Provides structured interactive debugging primitives for `svpp::sim::Kernel`:
//   1. **Signal Control (IEEE 1800-2023 §10.6.2):**
//        - `ForceSignal(path, Logic4)` overrides both procedural and continuous
//          assignments until released.
//        - `ReleaseSignal(path)` clears the force plane and immediately wakes
//          continuous drivers (`assign`, gates, `always_comb`) so driven nets
//          re-evaluate cleanly.
//        - `DepositSignal(path, Logic4)` performs a one-shot overwrite of the
//          driven plane that persists until the next normal driver write.
//   2. **Breakpoint & Watchpoint Engine (`DebugController`):**
//        - Line breakpoints (`file:line`, matching full path or basename).
//        - Signal watchpoints (`signal` on any change, or `signal == val`).
//        - Time breakpoints (`@time`, stopping cleanly at the exact timestamp).
//        - Enable / disable / remove / list with structured `StopEvent` output.
//   3. **Plusargs (`$test$plusargs` / `$value$plusargs`, IEEE 1800 §21.6):**
//        - Pure-C++23 prefix matching and `%d/%u/%h/%x/%o/%b/%s` parsing.
// =============================================================================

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

enum class BreakpointKind : uint8_t {
  kLine,
  kTime,
  kWatch,
};

[[nodiscard]] std::string_view BreakpointKindName(BreakpointKind kind) noexcept;

/// Comparison predicate for conditional signal watchpoints.
enum class WatchPredicateKind : uint8_t {
  kAnyChange = 0,
  kEqual,
  kNotEqual,
  kGreaterThan,
  kLessThan,
  kHasX,
  kHasZ,
  kCustom,
};

struct BreakpointInfo {
  uint32_t id = 0;
  BreakpointKind kind = BreakpointKind::kLine;
  bool enabled = true;
  uint64_t hit_count = 0;
  // Kind-specific fields:
  std::string file;                       ///< For `kLine` (basename or full path)
  uint32_t line = 0;                      ///< For `kLine`
  uint64_t target_time = 0;               ///< For `kTime`
  SignalId signal = SignalId::Invalid();  ///< For `kWatch`
  std::string signal_path;                ///< For `kWatch`
  std::optional<Logic4> match_value;      ///< Optional `signal == val` filter for `kWatch`
  WatchPredicateKind watch_pred = WatchPredicateKind::kAnyChange;
  std::function<bool(const Logic4&, const StateBuffer&)> custom_watch_pred;
  std::function<bool(const StateBuffer&)> custom_line_pred;
};

enum class StopReason : uint8_t {
  kNone,
  kFinished,
  kEventExhausted,
  kTimeLimit,
  kExternalStop,
  kStepComplete,
  kBreakpointLine,
  kBreakpointTime,
  kWatchpoint,
};

[[nodiscard]] std::string_view StopReasonName(StopReason reason) noexcept;

struct StopEvent {
  StopReason reason = StopReason::kNone;
  uint32_t breakpoint_id = 0;
  uint64_t time = 0;
  uint32_t delta = 0;
  std::string location;     ///< `"file:line"` when stopped at a line breakpoint
  std::string signal_path;  ///< Signal path when stopped at a watchpoint
  std::string detail;       ///< Human-readable summary
};

struct ActiveForceInfo {
  SignalId id = SignalId::Invalid();
  std::string path;
  std::string value;
};

/// Manages line breakpoints, time breakpoints, and signal watchpoints for a `Kernel`.
class DebugController {
 public:
  DebugController() = default;

  [[nodiscard]] uint32_t AddLineBreakpoint(std::string file, uint32_t line);
  [[nodiscard]] uint32_t AddConditionalLineBreakpoint(
      std::string file, uint32_t line, std::function<bool(const StateBuffer&)> predicate);
  [[nodiscard]] uint32_t AddTimeBreakpoint(uint64_t time);
  [[nodiscard]] Result<uint32_t> AddWatchpoint(const ir::SimDesign& design,
                                               std::string_view signal_path,
                                               std::optional<Logic4> match_value = std::nullopt);
  [[nodiscard]] Result<uint32_t> AddConditionalWatchpoint(
      const ir::SimDesign& design, std::string_view signal_path, WatchPredicateKind predicate,
      std::optional<Logic4> target_value = std::nullopt,
      std::function<bool(const Logic4&, const StateBuffer&)> custom_pred = {});

  bool SetEnabled(uint32_t id, bool enabled) noexcept;
  bool Remove(uint32_t id) noexcept;
  void Clear() noexcept;

  [[nodiscard]] const std::vector<BreakpointInfo>& Breakpoints() const noexcept {
    return breakpoints_;
  }
  [[nodiscard]] bool HasActiveBreakpoints() const noexcept;

  /// Checks whether executing a statement at `loc` hits an enabled line breakpoint.
  [[nodiscard]] std::optional<StopEvent> CheckLineHit(const ir::SimDesign& design, SourceLoc loc,
                                                      uint64_t time, uint32_t delta,
                                                      const StateBuffer* state = nullptr);

  /// Checks whether a signal transition hits an enabled watchpoint.
  [[nodiscard]] std::optional<StopEvent> CheckWatchHit(SignalId sig, const Logic4& new_val,
                                                       uint64_t time, uint32_t delta,
                                                       const StateBuffer* state = nullptr);

  /// Returns the earliest enabled time breakpoint strictly greater than `after_time`, if any.
  [[nodiscard]] std::optional<uint64_t> NextTimeBreakpoint(uint64_t after_time) const noexcept;

  /// Checks whether reaching `cur_time` hits an enabled time breakpoint (not yet fired at
  /// `cur_time`).
  [[nodiscard]] std::optional<StopEvent> CheckTimeHit(uint64_t cur_time, uint32_t delta);

  void ResetTimeHitState() noexcept { last_fired_time_bp_time_.reset(); }

 private:
  std::vector<BreakpointInfo> breakpoints_;
  uint32_t next_id_ = 1;
  std::optional<uint64_t> last_fired_time_bp_time_;
};

/// Evaluates IEEE 1800-2023 §21.6 `$test$plusargs(prefix)` against `plusargs` (no leading `+`).
[[nodiscard]] bool MatchTestPlusarg(const std::vector<std::string>& plusargs,
                                    std::string_view prefix) noexcept;

/// Parses a value-plusarg match for IEEE 1800-2023 §21.6 `$value$plusargs(fmt, var)`.
struct ParsedPlusargValue {
  bool is_string = false;
  bool is_real = false;
  double real_val = 0.0;
  Logic4 bits = Logic4::Zero(32, true);
  std::string str;
};

[[nodiscard]] std::optional<ParsedPlusargValue> MatchValuePlusarg(
    const std::vector<std::string>& plusargs, std::string_view fmt_str, uint32_t dest_width,
    bool dest_signed);

}  // namespace svpp::sim
