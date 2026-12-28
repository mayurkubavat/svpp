/// @file sim_controller.cpp
/// @brief Pure-C++23 `SimController` implementation: hierarchical scope navigation,
///        non-re-entrant stop-action trampoline, timed force/deposit/release,
///        IEEE 1735 IP-protection filtering, control policy enforcement, and checkpointing.

#include "svpp/control/sim_controller.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <limits>
#include <system_error>
#include <utility>

#include "svpp/base/text_util.hpp"
#include "svpp/ir/gls_timing.hpp"

namespace svpp::control {

namespace {

struct ScopedReentrancyGuard {
  bool& flag;
  explicit ScopedReentrancyGuard(bool& f) noexcept : flag(f) { flag = true; }
  ~ScopedReentrancyGuard() { flag = false; }
  ScopedReentrancyGuard(const ScopedReentrancyGuard&) = delete;
  ScopedReentrancyGuard& operator=(const ScopedReentrancyGuard&) = delete;
};

[[nodiscard]] bool IsArrayDebugAllowed(const ir::SimDesign& design, ArrayId aid) noexcept {
  if (!aid.IsValid() || aid.Index() >= design.arrays.size()) {
    return false;
  }
  const ir::SimArray& a = design.arrays[aid.Index()];
  if (!a.ip_protected) {
    return true;
  }
  if (!a.scope.IsValid() || a.scope.Index() >= design.scopes.size()) {
    return false;
  }
  const ir::SimScope& sc = design.scopes[a.scope.Index()];
  return !sc.ip_protected || sc.ip_rights.allow_debug || sc.ip_rights.IsViewportSignal(a.name);
}

[[nodiscard]] bool IsPathAtOrInsideRoot(const std::filesystem::path& target,
                                        const std::filesystem::path& canon_root,
                                        bool require_strictly_inside) {
  auto root_it = canon_root.begin();
  auto target_it = target.begin();
  while (root_it != canon_root.end()) {
    if (root_it->empty()) {
      ++root_it;
      continue;
    }
    while (target_it != target.end() && target_it->empty()) {
      ++target_it;
    }
    if (target_it == target.end() || *target_it != *root_it) {
      return false;
    }
    ++root_it;
    ++target_it;
  }
  while (target_it != target.end() && target_it->empty()) {
    ++target_it;
  }
  return !require_strictly_inside || target_it != target.end();
}

[[nodiscard]] Result<std::filesystem::path> ResolveFollowingAllSymlinks(
    const std::filesystem::path& base, const std::filesystem::path& rel_or_abs,
    const std::filesystem::path& canon_root, std::string_view op, size_t& symlink_hops,
    bool& entered_root) {
  constexpr size_t kMaxSymlinkHops = 32u;
  std::filesystem::path resolved = rel_or_abs.is_absolute() ? rel_or_abs.root_path() : base;
  const std::filesystem::path to_walk =
      rel_or_abs.is_absolute() ? rel_or_abs.relative_path() : rel_or_abs;

  for (const auto& comp : to_walk) {
    if (comp.empty() || comp == ".") {
      continue;
    }
    if (comp == "..") {
      if (resolved.has_relative_path()) {
        resolved = resolved.parent_path();
      }
      if (entered_root &&
          !IsPathAtOrInsideRoot(resolved, canon_root, /*require_strictly_inside=*/false)) {
        return std::unexpected(Error::Make(
            ErrorCode::kInvalidOption,
            fmt::format("{} denied: intermediate path component escapes allowed_io_root", op)));
      }
      continue;
    }
    std::filesystem::path candidate = resolved / comp;
    std::error_code st_ec;
    const std::filesystem::file_status st = std::filesystem::symlink_status(candidate, st_ec);
    if (st_ec && st.type() != std::filesystem::file_type::not_found &&
        st_ec != std::errc::no_such_file_or_directory && st_ec != std::errc::not_a_directory) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("{} failed to inspect path '{}'", op, candidate.string())));
    }
    if (std::filesystem::is_symlink(st)) {
      if (++symlink_hops > kMaxSymlinkHops) {
        return std::unexpected(Error::Make(
            ErrorCode::kInvalidOption,
            fmt::format("{} denied: symlink resolution exceeded {} hops", op, kMaxSymlinkHops)));
      }
      std::error_code rl_ec;
      const std::filesystem::path target = std::filesystem::read_symlink(candidate, rl_ec);
      if (rl_ec || target.empty()) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, fmt::format("{} failed to read symlink '{}'", op, candidate.string())));
      }
      const bool was_inside = entered_root;
      bool sub_entered = !target.is_absolute() && was_inside;
      SVPP_ASSIGN_OR_RETURN(resolved, ResolveFollowingAllSymlinks(resolved, target, canon_root, op,
                                                                  symlink_hops, sub_entered));
      if (was_inside &&
          !IsPathAtOrInsideRoot(resolved, canon_root, /*require_strictly_inside=*/false)) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption,
                        fmt::format("{} denied: symlink '{}' escapes allowed_io_root", op,
                                    candidate.string())));
      }
    } else {
      resolved = std::move(candidate);
    }
    if (!entered_root &&
        IsPathAtOrInsideRoot(resolved, canon_root, /*require_strictly_inside=*/false)) {
      entered_root = true;
    }
  }
  return resolved;
}

[[nodiscard]] std::string NormalizeHierSeparators(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  bool in_escaped = false;
  for (const char ch : raw) {
    if (in_escaped) {
      out.push_back(ch);
      if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
        in_escaped = false;
      }
      continue;
    }
    if (ch == '\\') {
      in_escaped = true;
      out.push_back(ch);
      continue;
    }
    out.push_back(ch == '/' ? '.' : ch);
  }
  return out;
}

}  // namespace

SimController::SimController(const ir::SimDesign& design, sim::Kernel& kernel,
                             WaveDumpManager& dumps, wavedb::WaveDb* wavedb)
    : design_(design), kernel_(kernel), dumps_(dumps), wavedb_(wavedb) {}

Status SimController::ValidateIoPath(const std::filesystem::path& path, std::string_view op) const {
  if (!policy_.allow_file_io) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       fmt::format("{} denied: file I/O disabled by policy", op)));
  }
  const std::string raw = path.string();
  if (raw.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("{} requires a non-empty path", op)));
  }
  if (raw.find('\0') != std::string::npos) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       fmt::format("{} path contains embedded NUL byte", op)));
  }
  if (!policy_.allowed_io_root.empty()) {
    std::error_code ec;
    std::filesystem::path root_input = policy_.allowed_io_root;
    if (!root_input.is_absolute()) {
      root_input = std::filesystem::absolute(root_input, ec);
      if (ec || root_input.empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, fmt::format("{} failed to resolve allowed_io_root '{}'", op,
                                                    policy_.allowed_io_root.string())));
      }
    }
    const std::filesystem::path canon_root = std::filesystem::weakly_canonical(root_input, ec);
    if (ec || canon_root.empty()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("{} failed to resolve allowed_io_root '{}'", op,
                                                  policy_.allowed_io_root.string())));
    }
    std::filesystem::path abs_target = path;
    if (!abs_target.is_absolute()) {
      const std::filesystem::path cwd = std::filesystem::current_path(ec);
      if (ec || cwd.empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, fmt::format("{} failed to resolve path '{}'", op, raw)));
      }
      abs_target = cwd / abs_target;
    }
    size_t symlink_hops = 0u;
    bool entered_root = false;
    SVPP_ASSIGN_OR_RETURN(const std::filesystem::path canon_target,
                          ResolveFollowingAllSymlinks(abs_target.root_path(), abs_target,
                                                      canon_root, op, symlink_hops, entered_root));
    if (!IsPathAtOrInsideRoot(canon_target, canon_root, /*require_strictly_inside=*/false)) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption,
                      fmt::format("{} denied: path '{}' outside allowed_io_root '{}'", op, raw,
                                  policy_.allowed_io_root.string())));
    }
    if (!IsPathAtOrInsideRoot(canon_target, canon_root, /*require_strictly_inside=*/true)) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption,
                      fmt::format("{} denied: path '{}' must be inside allowed_io_root", op, raw)));
    }
  }
  return OkStatus();
}

Status SimController::SaveCheckpoint(const std::filesystem::path& path) {
  SVPP_RETURN_IF_ERROR(ValidateIoPath(path, "save"));
  return kernel_.SaveCheckpoint(path);
}

Status SimController::RestoreCheckpoint(const std::filesystem::path& path) {
  if (in_stop_action_) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        "re-entrant checkpoint restore inside a stop-action callback is not supported"));
  }
  if (policy_.read_only) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "restore denied in read-only control mode"));
  }
  SVPP_RETURN_IF_ERROR(ValidateIoPath(path, "restore"));
  const uint64_t time_before = kernel_.CurrentTime();
  SVPP_RETURN_IF_ERROR(kernel_.LoadCheckpoint(path));
  printed_stdout_len_ = 0;
  CancelAllScheduledForces();
  if (kernel_.CurrentTime() < time_before) {
    SVPP_RETURN_IF_ERROR(dumps_.CloseAll());
  }
  return OkStatus();
}

Result<std::string> SimController::SetScope(std::string_view path) {
  std::string_view trimmed = base::TrimAscii(path);
  if (trimmed.empty() || trimmed == "/" || trimmed == ".") {
    if (trimmed == "/") {
      current_scope_.clear();
    }
    return current_scope_;
  }
  if (trimmed == "..") {
    return ScopeUp();
  }
  const bool anchored = !trimmed.empty() && (trimmed.front() == '/' || trimmed.front() == '.');
  if (anchored) {
    trimmed.remove_prefix(1u);
  }
  while (trimmed.size() > 1u && trimmed.back() == '/') {
    trimmed.remove_suffix(1u);
  }
  const std::string candidate = NormalizeHierSeparators(trimmed);
  auto has_allowed_scope = [&](const std::string& sp) -> bool {
    const auto sc = design_.FindScope(sp);
    return sc.has_value() && design_.IsScopeDebugAllowed(*sc);
  };
  if (!anchored && !current_scope_.empty()) {
    const std::string rel = fmt::format("{}.{}", current_scope_, candidate);
    if (has_allowed_scope(rel)) {
      current_scope_ = rel;
      return current_scope_;
    }
  }
  if (has_allowed_scope(candidate)) {
    current_scope_ = candidate;
    return current_scope_;
  }
  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown scope '{}'", path)));
}

std::string SimController::ScopeUp() {
  const size_t dot = current_scope_.rfind('.');
  if (dot == std::string::npos) {
    current_scope_.clear();
  } else {
    current_scope_.resize(dot);
  }
  return current_scope_;
}

std::string SimController::ResolvePath(std::string_view path) const {
  std::string_view trimmed = base::TrimAscii(path);
  if (!trimmed.empty() && (trimmed.front() == '/' || trimmed.front() == '.')) {
    trimmed.remove_prefix(1u);
    return NormalizeHierSeparators(trimmed);
  }
  std::string normalized = NormalizeHierSeparators(trimmed);
  if (!current_scope_.empty()) {
    std::string rel = fmt::format("{}.{}", current_scope_, normalized);
    if (const auto sid = design_.FindSignal(rel);
        sid.has_value() && design_.IsSignalDebugAllowed(*sid)) {
      return rel;
    }
    if (const auto aid = design_.FindArray(rel);
        aid.has_value() && IsArrayDebugAllowed(design_, *aid)) {
      return rel;
    }
    if (const auto sc = design_.FindScope(rel);
        sc.has_value() && design_.IsScopeDebugAllowed(*sc)) {
      return rel;
    }
  }
  return normalized;
}

Result<SimController::StopDispatchOutcome> SimController::DispatchStopAction(
    const sim::StopEvent& ev, const StopActionCallback& on_stop,
    const StopConditionCallback& eval_condition) {
  if (ev.breakpoint_id == 0u) {
    return StopDispatchOutcome::kStop;
  }
  auto it = stop_actions_.find(ev.breakpoint_id);
  if (it == stop_actions_.end()) {
    return StopDispatchOutcome::kStop;
  }

  ScopedReentrancyGuard guard(in_stop_action_);

  const std::string cond_copy = it->second.condition_expr;
  if (!cond_copy.empty() && eval_condition) {
    SVPP_ASSIGN_OR_RETURN(const bool cond_ok, eval_condition(ev.breakpoint_id, cond_copy));
    if (kernel_.IsFinished() || kernel_.IsStopRequested()) {
      return StopDispatchOutcome::kStop;
    }
    if (!cond_ok) {
      return StopDispatchOutcome::kContinue;
    }
    it = stop_actions_.find(ev.breakpoint_id);
    if (it == stop_actions_.end()) {
      return StopDispatchOutcome::kStop;
    }
  }

  ++it->second.seen_hits;
  if (it->second.seen_hits <= it->second.skip_count) {
    return StopDispatchOutcome::kContinue;
  }

  // Copy action fields BEFORE invoking `on_stop` so self-deleting callbacks (`stop -delete $id`)
  // cannot invalidate references into `stop_actions_`.
  const std::string script_copy = it->second.script;
  bool stop_requested = !it->second.auto_continue;
  if (!script_copy.empty() && on_stop) {
    SVPP_RETURN_IF_ERROR(on_stop(ev.breakpoint_id, script_copy, stop_requested));
  }
  if (stop_requested || kernel_.IsFinished() || kernel_.IsStopRequested()) {
    return StopDispatchOutcome::kStop;
  }
  SVPP_RETURN_IF_ERROR(dumps_.MaterializePending(kernel_.CurrentTime(), kernel_.State()));
  return StopDispatchOutcome::kContinue;
}

Result<sim::RunResult> SimController::RunWithActions(std::optional<uint64_t> ticks, bool absolute,
                                                     const StopActionCallback& on_stop,
                                                     const StopConditionCallback& eval_condition) {
  if (in_stop_action_) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    "re-entrant run/step inside a stop-action callback is not supported"));
  }
  SVPP_RETURN_IF_ERROR(dumps_.MaterializePending(kernel_.CurrentTime(), kernel_.State()));

  std::optional<uint64_t> target_abs;
  if (ticks.has_value()) {
    if (absolute) {
      target_abs = ticks;
    } else {
      const uint64_t now = kernel_.CurrentTime();
      target_abs = (*ticks > std::numeric_limits<uint64_t>::max() - now)
                       ? std::numeric_limits<uint64_t>::max()
                       : (now + *ticks);
    }
  }

  constexpr uint64_t kMaxTrampolineIters = 1000000u;
  for (uint64_t iter = 0; iter < kMaxTrampolineIters; ++iter) {
    Result<sim::RunResult> res =
        target_abs.has_value() ? kernel_.RunUntil(*target_abs) : kernel_.Run();
    if (!res.has_value()) {
      return res;
    }
    has_run_ = true;
    last_result_ = std::move(*res);
    SVPP_ASSIGN_OR_RETURN(const StopDispatchOutcome outcome,
                          DispatchStopAction(last_result_.stop_event, on_stop, eval_condition));
    if (outcome == StopDispatchOutcome::kStop) {
      return last_result_;
    }
    if (target_abs.has_value() && kernel_.CurrentTime() > *target_abs) {
      return last_result_;
    }
  }
  return std::unexpected(
      Error::Make(ErrorCode::kRuntime, "stop-action trampoline exceeded safety iteration cap"));
}

Result<sim::RunResult> SimController::StepTime(uint64_t count, const StopActionCallback& on_stop,
                                               const StopConditionCallback& eval_condition) {
  if (in_stop_action_) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    "re-entrant run/step inside a stop-action callback is not supported"));
  }
  SVPP_RETURN_IF_ERROR(dumps_.MaterializePending(kernel_.CurrentTime(), kernel_.State()));
  const uint64_t target_steps = std::max<uint64_t>(1u, count);
  uint64_t completed_steps = 0;
  uint64_t bp_continues = 0;
  constexpr uint64_t kMaxTrampolineIters = 1000000u;

  while (completed_steps < target_steps) {
    const uint64_t batch =
        kernel_.Debugger().HasActiveBreakpoints() ? 1u : (target_steps - completed_steps);
    SVPP_ASSIGN_OR_RETURN(sim::RunResult res, kernel_.StepTime(batch));
    has_run_ = true;
    last_result_ = std::move(res);
    if (last_result_.stop_event.breakpoint_id != 0u) {
      SVPP_ASSIGN_OR_RETURN(const StopDispatchOutcome outcome,
                            DispatchStopAction(last_result_.stop_event, on_stop, eval_condition));
      if (outcome == StopDispatchOutcome::kStop) {
        return last_result_;
      }
      if (++bp_continues >= kMaxTrampolineIters) {
        return std::unexpected(
            Error::Make(ErrorCode::kRuntime, "step-time trampoline exceeded safety iteration cap"));
      }
      continue;
    }
    if (last_result_.stop_event.reason == sim::StopReason::kStepComplete) {
      completed_steps += batch;
      continue;
    }
    return last_result_;
  }
  return last_result_;
}

Result<sim::RunResult> SimController::StepDelta(uint64_t count) {
  if (in_stop_action_) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    "re-entrant run/step inside a stop-action callback is not supported"));
  }
  SVPP_RETURN_IF_ERROR(dumps_.MaterializePending(kernel_.CurrentTime(), kernel_.State()));
  SVPP_ASSIGN_OR_RETURN(sim::RunResult res, kernel_.StepDelta(count));
  has_run_ = true;
  last_result_ = std::move(res);
  return last_result_;
}

Result<SignalReadResult> SimController::GetSignal(std::string_view path, SignalRadix radix) const {
  const std::string resolved = ResolvePath(path);
  const auto sid = design_.FindSignal(resolved);
  if (!sid.has_value() || !design_.IsSignalDebugAllowed(*sid)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown signal '{}'", path)));
  }
  const ir::SimSignal& sig = design_.signals[sid->Index()];
  SignalReadResult out;
  out.full_path = sig.full_path;
  out.width = sig.width;
  out.is_signed = sig.is_signed;
  out.is_forced = kernel_.State().IsForced(*sid);
  if (sig.hvl_kind == ir::HvlKind::kString) {
    out.formatted = kernel_.ReadStringSignal(*sid);
    out.raw_value = Logic4::Zero(1);
    return out;
  }
  SVPP_ASSIGN_OR_RETURN(out.raw_value, kernel_.State().ReadEffective(*sid));
  out.formatted = FormatLogic4Radix(out.raw_value, radix);
  return out;
}

void SimController::ScheduleCancelForce(SignalId sid, std::string resolved, uint64_t cancel_delay,
                                        uint64_t gen) {
  if (cancel_delay == 0u ||
      cancel_delay > std::numeric_limits<uint64_t>::max() - kernel_.CurrentTime()) {
    return;
  }
  std::weak_ptr<bool> guard = alive_token_;
  kernel_.ScheduleAfterDelay(
      cancel_delay, [this, guard = std::move(guard), sid, resolved = std::move(resolved), gen]() {
        if (guard.expired()) {
          return;
        }
        const auto it = force_gen_.find(sid.raw);
        if (it == force_gen_.end() || it->second != gen) {
          return;
        }
        const Status st = kernel_.ReleaseSignal(resolved);
        (void)st;
      });
}

void SimController::ScheduleRepeatForce(SignalId sid, std::string resolved, Logic4 val,
                                        ForceMode mode, std::optional<uint64_t> cancel_ticks,
                                        uint64_t delay, uint64_t period, uint64_t gen) {
  if (delay == 0u || period == 0u ||
      delay > std::numeric_limits<uint64_t>::max() - kernel_.CurrentTime()) {
    return;
  }
  std::weak_ptr<bool> guard = alive_token_;
  kernel_.ScheduleAfterDelay(
      delay, [this, guard = std::move(guard), sid, resolved = std::move(resolved),
              val = std::move(val), mode, cancel_ticks, period, gen]() {
        if (guard.expired() || kernel_.IsFinished()) {
          return;
        }
        const auto it = force_gen_.find(sid.raw);
        if (it == force_gen_.end() || it->second != gen) {
          return;
        }
        const Status st = (mode == ForceMode::kFreeze) ? kernel_.ForceSignal(resolved, val)
                                                       : kernel_.DepositSignal(resolved, val);
        (void)st;
        if (cancel_ticks.has_value() && mode == ForceMode::kFreeze) {
          ScheduleCancelForce(sid, resolved, *cancel_ticks, gen);
        }
        ScheduleRepeatForce(sid, resolved, val, mode, cancel_ticks, period, period, gen);
      });
}

void SimController::CancelAllScheduledForces() noexcept {
  force_gen_.clear();
}

Status SimController::ApplyForce(std::string_view path, std::string_view value_str, ForceMode mode,
                                 std::optional<uint64_t> after_ticks,
                                 std::optional<uint64_t> cancel_ticks,
                                 std::optional<uint64_t> repeat_ticks) {
  if (policy_.read_only) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "force/deposit denied in read-only control mode"));
  }
  const std::string resolved = ResolvePath(path);
  if (const auto aidx = design_.FindSignalAlias(resolved);
      aidx.has_value() && *aidx < design_.signal_aliases.size() &&
      design_.signal_aliases[*aidx].is_input_port) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("cannot force/deposit collapsed input port '{}'; recompile with "
                                "preserve_port_signals = true",
                                resolved)));
  }
  const auto sid = design_.FindSignal(resolved);
  if (!sid.has_value() || !design_.IsSignalDebugAllowed(*sid)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown signal '{}'", path)));
  }

  const uint64_t now = kernel_.CurrentTime();
  const uint64_t after = after_ticks.value_or(0u);
  if (after > std::numeric_limits<uint64_t>::max() - now) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "force -after delay overflows simulation time"));
  }
  const uint64_t apply_time = now + after;
  if (cancel_ticks.has_value()) {
    if (*cancel_ticks == 0u) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "force -cancel delay must be greater than zero"));
    }
    if (*cancel_ticks > std::numeric_limits<uint64_t>::max() - apply_time) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "force -cancel delay overflows simulation time"));
    }
  }
  if (repeat_ticks.has_value()) {
    if (*repeat_ticks == 0u) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "force -repeat period must be greater than zero"));
    }
    if (cancel_ticks.has_value() && *cancel_ticks >= *repeat_ticks) {
      return std::unexpected(Error::Make(
          ErrorCode::kInvalidOption, "force -cancel delay must be smaller than -repeat period"));
    }
    const uint64_t period = *repeat_ticks;
    if (period > std::numeric_limits<uint64_t>::max() - after) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "force -repeat period overflows delay"));
    }
    const uint64_t first_repeat = after + period;
    if (first_repeat > std::numeric_limits<uint64_t>::max() - now) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                         "force -repeat schedule overflows simulation time"));
    }
  }

  const ir::SimSignal& sig = design_.signals[sid->Index()];
  SVPP_ASSIGN_OR_RETURN(Logic4 val, ParseSignalValue(value_str, sig.width, sig.is_signed));

  const uint64_t gen = next_force_gen_++;
  force_gen_[sid->raw] = gen;

  if (after > 0u) {
    std::weak_ptr<bool> guard = alive_token_;
    kernel_.ScheduleAfterDelay(after, [this, guard = std::move(guard), sid = *sid, resolved, val,
                                       mode, cancel_ticks, gen]() {
      if (guard.expired() || kernel_.IsFinished()) {
        return;
      }
      const auto it = force_gen_.find(sid.raw);
      if (it == force_gen_.end() || it->second != gen) {
        return;
      }
      const Status st = (mode == ForceMode::kFreeze) ? kernel_.ForceSignal(resolved, val)
                                                     : kernel_.DepositSignal(resolved, val);
      (void)st;
      if (cancel_ticks.has_value() && mode == ForceMode::kFreeze) {
        ScheduleCancelForce(sid, resolved, *cancel_ticks, gen);
      }
    });
  } else {
    if (mode == ForceMode::kFreeze) {
      SVPP_RETURN_IF_ERROR(kernel_.ForceSignal(resolved, val));
    } else {
      SVPP_RETURN_IF_ERROR(kernel_.DepositSignal(resolved, val));
    }
    if (cancel_ticks.has_value() && mode == ForceMode::kFreeze) {
      ScheduleCancelForce(*sid, resolved, *cancel_ticks, gen);
    }
  }

  if (repeat_ticks.has_value()) {
    const uint64_t period = *repeat_ticks;
    ScheduleRepeatForce(*sid, resolved, std::move(val), mode, cancel_ticks, after + period, period,
                        gen);
  }
  return OkStatus();
}

Status SimController::Release(std::string_view path) {
  if (policy_.read_only) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "release denied in read-only control mode"));
  }
  const std::string_view trimmed = base::TrimAscii(path);
  if (trimmed == "*") {
    CancelAllScheduledForces();
    for (const auto& f : kernel_.ActiveForces()) {
      if (!design_.IsSignalDebugAllowed(f.id)) {
        continue;
      }
      SVPP_RETURN_IF_ERROR(kernel_.ReleaseSignal(f.path));
    }
    return OkStatus();
  }
  const std::string resolved = ResolvePath(trimmed);
  if (const auto aidx = design_.FindSignalAlias(resolved);
      aidx.has_value() && *aidx < design_.signal_aliases.size() &&
      design_.signal_aliases[*aidx].is_input_port) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("cannot release collapsed input port '{}'; recompile with "
                                "preserve_port_signals = true",
                                resolved)));
  }
  const auto sid = design_.FindSignal(resolved);
  if (!sid.has_value() || !design_.IsSignalDebugAllowed(*sid)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown signal '{}'", path)));
  }
  force_gen_.erase(sid->raw);
  return kernel_.ReleaseSignal(resolved);
}

void SimController::SetStopAction(uint32_t bp_id, StopAction action) {
  stop_actions_.insert_or_assign(bp_id, std::move(action));
}

void SimController::ClearStopAction(uint32_t bp_id) {
  stop_actions_.erase(bp_id);
}

const StopAction* SimController::GetStopAction(uint32_t bp_id) const noexcept {
  const auto it = stop_actions_.find(bp_id);
  return (it == stop_actions_.end()) ? nullptr : &it->second;
}

std::vector<std::string> SimController::FindScopes(std::string_view glob, bool scoped) const {
  std::vector<std::string> out;
  const std::string prefix = current_scope_.empty() ? std::string() : (current_scope_ + ".");
  for (const auto& sc : design_.scopes) {
    if (!design_.IsScopeDebugAllowed(sc.id)) {
      continue;
    }
    if (scoped && !current_scope_.empty() && sc.full_path != current_scope_ &&
        !sc.full_path.starts_with(prefix)) {
      continue;
    }
    if (ir::GlobMatchHier(glob, sc.full_path) || ir::GlobMatchHier(glob, sc.name)) {
      out.push_back(sc.full_path);
    }
  }
  return out;
}

std::vector<std::string> SimController::FindSignals(std::string_view glob, bool scoped) const {
  std::vector<std::string> out;
  const std::string prefix = current_scope_.empty() ? std::string() : (current_scope_ + ".");
  for (const auto& s : design_.signals) {
    if (!design_.IsSignalDebugAllowed(s.id)) {
      continue;
    }
    if (scoped && !current_scope_.empty() && !s.full_path.starts_with(prefix)) {
      continue;
    }
    if (ir::GlobMatchHier(glob, s.full_path) || ir::GlobMatchHier(glob, s.name)) {
      out.push_back(s.full_path);
    }
  }
  return out;
}

Result<std::string> SimController::DescribeObject(std::string_view path) const {
  const std::string resolved = ResolvePath(path);
  if (const auto sid = design_.FindSignal(resolved);
      sid.has_value() && design_.IsSignalDebugAllowed(*sid)) {
    const ir::SimSignal& s = design_.signals[sid->Index()];
    auto val_res = kernel_.State().ReadEffective(*sid);
    const std::string val_str =
        val_res.has_value() ? val_res->FormatCompactSv() : Logic4::AllX(s.width).FormatCompactSv();
    return fmt::format("{} : {} [{}:0] ({}, value={}{})", s.full_path,
                       (s.net_kind != NetKind::kVar) ? "net" : "var",
                       s.width > 0u ? (s.width - 1u) : 0u, s.is_signed ? "signed" : "unsigned",
                       val_str, kernel_.State().IsForced(*sid) ? ", FORCED" : "");
  }
  if (const auto aid = design_.FindArray(resolved);
      aid.has_value() && IsArrayDebugAllowed(design_, *aid)) {
    const ir::SimArray& a = design_.arrays[aid->Index()];
    return fmt::format("{} : array[{}] of [{}:0]", a.full_path, a.total_elems,
                       a.elem_width > 0u ? (a.elem_width - 1u) : 0u);
  }
  if (const auto sc_id = design_.FindScope(resolved);
      sc_id.has_value() && design_.IsScopeDebugAllowed(*sc_id)) {
    const ir::SimScope& sc = design_.scopes[sc_id->Index()];
    return fmt::format("{} : scope (module {})", sc.full_path, sc.module_name);
  }
  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown object '{}'", path)));
}

Result<std::string> SimController::Finish() {
  SVPP_RETURN_IF_ERROR(kernel_.FinishSession());
  has_run_ = true;
  kernel_.SyncRunResultSummary(last_result_);
  last_result_.finished_by_system_task = true;
  last_result_.hit_time_limit = false;
  last_result_.stop_event = sim::StopEvent{
      .reason = sim::StopReason::kFinished,
      .time = kernel_.CurrentTime(),
      .delta = kernel_.CurrentDelta(),
      .detail = fmt::format("simulation finished at t={}", kernel_.CurrentTime()),
  };
  return DrainStdoutDelta(last_result_);
}

std::string SimController::DrainStdoutDelta(const sim::RunResult& res) {
  if (res.stdout_text.size() <= printed_stdout_len_) {
    return {};
  }
  std::string delta = res.stdout_text.substr(printed_stdout_len_);
  printed_stdout_len_ = res.stdout_text.size();
  return delta;
}

}  // namespace svpp::control
