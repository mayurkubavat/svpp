/// @file tcl_commands_debug.cpp
/// @brief Breakpoint/watchpoint `::svpp::stop` command, pure-C++ relational and deferred-Tcl
///        condition watchpoints, and shared safe-I/O path validation.

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "tcl_internal.hpp"

namespace svpp::tcl::detail {

Result<std::filesystem::path> CheckSafeFileIo(const EngineState& state, std::string_view cmd,
                                              std::string_view raw_path) {
  if (raw_path.empty() || raw_path.find('\0') != std::string_view::npos) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, fmt::format("{}: path is empty or contains embedded NUL", cmd)));
  }
  if (state.opts.safe_interp) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("{}: filesystem I/O is disabled in safe interpreter mode", cmd)));
  }
  std::filesystem::path p(raw_path);
  SVPP_RETURN_IF_ERROR(state.ctrl.ValidateIoPath(p, cmd));
  return p;
}

namespace {

// Pure-C++ signed/unsigned 4-state comparison used by `>=` and `<=` watchpoint predicates
// (captures zero Tcl state; safe even if `TclEngine` is destroyed before `Kernel`).
std::optional<int> CompareLogic4Local(const Logic4& a, const Logic4& b, bool as_signed) {
  if (!a.IsKnown() || !b.IsKnown()) {
    return std::nullopt;
  }
  const uint32_t w = std::max(a.Width(), b.Width());
  const Logic4 sa = a.Resize(w, as_signed && a.IsSigned());
  const Logic4 sb = b.Resize(w, as_signed && b.IsSigned());
  if (as_signed) {
    const bool neg_a = sa.Bit(w - 1u) == Bit4::kOne;
    const bool neg_b = sb.Bit(w - 1u) == Bit4::kOne;
    if (neg_a != neg_b) {
      return neg_a ? -1 : 1;
    }
  }
  for (uint32_t i = w; i-- > 0u;) {
    const Bit4 ba = sa.Bit(i);
    const Bit4 bb = sb.Bit(i);
    if (ba != bb) {
      return (ba == Bit4::kOne) ? 1 : -1;
    }
  }
  return 0;
}

bool IsSignalIdentChar(char ch) noexcept {
  const auto uc = static_cast<unsigned char>(ch);
  return std::isalnum(uc) != 0 || ch == '_' || ch == '$' || ch == '.';
}

bool ContainsBoundedToken(std::string_view haystack, std::string_view needle) noexcept {
  if (needle.empty() || needle.size() > haystack.size()) {
    return false;
  }
  size_t pos = haystack.find(needle);
  while (pos != std::string_view::npos) {
    const bool left_ok = (pos == 0u) || !IsSignalIdentChar(haystack[pos - 1u]);
    const size_t end = pos + needle.size();
    const bool right_ok = (end == haystack.size()) || !IsSignalIdentChar(haystack[end]);
    if (left_ok && right_ok) {
      return true;
    }
    pos = haystack.find(needle, pos + 1u);
  }
  return false;
}

struct ConditionWatchResult {
  std::vector<uint32_t> bp_ids;
  bool needs_tcl_eval = false;
};

// Parse simple `<sig> <op> <val>` watch condition into a pure-C++ watchpoint (never capturing
// `Tcl_Interp*`). For compound/general Tcl expressions, register unconditional `kAnyChange`
// watchpoints on all referenced debug-visible signals and evaluate `condition_expr` safely
// outside `Kernel::Run()` via `SimController`'s `StopConditionCallback`.
Result<ConditionWatchResult> RegisterConditionWatchpoint(EngineState& state,
                                                         std::string_view expr_text) {
  const std::string expr_str(base::TrimAscii(expr_text));
  if (expr_str.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "stop -condition expression cannot be empty"));
  }

  auto try_native_rel =
      [&](std::string_view op_tok,
          sim::WatchPredicateKind pred) -> std::optional<Result<ConditionWatchResult>> {
    const size_t pos = expr_str.find(op_tok);
    if (pos == std::string::npos) {
      return std::nullopt;
    }
    const std::string_view expr_view(expr_str);
    const std::string lhs = state.ctrl.ResolvePath(expr_view.substr(0, pos));
    const std::string_view rhs = base::TrimAscii(expr_view.substr(pos + op_tok.size()));
    const auto sid = state.ctrl.Design().FindSignal(lhs);
    if (!sid.has_value() || !state.ctrl.Design().IsSignalDebugAllowed(*sid)) {
      return std::nullopt;
    }
    const auto& sig = state.ctrl.Design().signals[sid->Index()];
    auto val = control::ParseSignalValue(rhs, sig.width, sig.is_signed);
    if (!val.has_value()) {
      return std::nullopt;
    }
    auto id = state.ctrl.Kernel().Debugger().AddConditionalWatchpoint(state.ctrl.Design(), lhs,
                                                                      pred, *val);
    if (!id.has_value()) {
      return std::unexpected(id.error());
    }
    return ConditionWatchResult{.bp_ids = {*id}, .needs_tcl_eval = false};
  };

  auto try_ge_le = [&](std::string_view op_tok,
                       bool is_ge) -> std::optional<Result<ConditionWatchResult>> {
    const size_t pos = expr_str.find(op_tok);
    if (pos == std::string::npos) {
      return std::nullopt;
    }
    const std::string_view expr_view(expr_str);
    const std::string lhs = state.ctrl.ResolvePath(expr_view.substr(0, pos));
    const std::string_view rhs = base::TrimAscii(expr_view.substr(pos + op_tok.size()));
    const auto sid = state.ctrl.Design().FindSignal(lhs);
    if (!sid.has_value() || !state.ctrl.Design().IsSignalDebugAllowed(*sid)) {
      return std::nullopt;
    }
    const auto& sig = state.ctrl.Design().signals[sid->Index()];
    auto val = control::ParseSignalValue(rhs, sig.width, sig.is_signed);
    if (!val.has_value()) {
      return std::nullopt;
    }
    const Logic4 target = val->Resize(sig.width, sig.is_signed);
    auto id = state.ctrl.Kernel().Debugger().AddConditionalWatchpoint(
        state.ctrl.Design(), lhs, sim::WatchPredicateKind::kCustom, std::nullopt,
        [target, is_ge](const Logic4& cur, const StateBuffer&) -> bool {
          const auto cmp = CompareLogic4Local(cur, target, cur.IsSigned());
          if (!cmp.has_value()) {
            return false;
          }
          return is_ge ? (*cmp >= 0) : (*cmp <= 0);
        });
    if (!id.has_value()) {
      return std::unexpected(id.error());
    }
    return ConditionWatchResult{.bp_ids = {*id}, .needs_tcl_eval = false};
  };

  // Match 3-char and 2-char relational operators BEFORE 1-char operators (`>`, `<`).
  if (auto r = try_native_rel("===", sim::WatchPredicateKind::kEqual); r.has_value()) {
    return *r;
  }
  if (auto r = try_native_rel("!==", sim::WatchPredicateKind::kNotEqual); r.has_value()) {
    return *r;
  }
  if (auto r = try_native_rel("==", sim::WatchPredicateKind::kEqual); r.has_value()) {
    return *r;
  }
  if (auto r = try_native_rel("!=", sim::WatchPredicateKind::kNotEqual); r.has_value()) {
    return *r;
  }
  if (auto r = try_ge_le(">=", true); r.has_value()) {
    return *r;
  }
  if (auto r = try_ge_le("<=", false); r.has_value()) {
    return *r;
  }
  if (auto r = try_native_rel(">", sim::WatchPredicateKind::kGreaterThan); r.has_value()) {
    return *r;
  }
  if (auto r = try_native_rel("<", sim::WatchPredicateKind::kLessThan); r.has_value()) {
    return *r;
  }

  // General Tcl expression: find ALL referenced debug-visible signals via bounded token matching.
  const std::vector<std::string> visible_sigs = state.ctrl.FindSignals("*", false);
  std::vector<std::string> matched_sigs;
  std::unordered_set<std::string> seen;
  for (const std::string& full_path : visible_sigs) {
    bool matched = ContainsBoundedToken(expr_str, full_path);
    if (!matched) {
      const size_t dot = full_path.rfind('.');
      const std::string_view leaf = (dot == std::string::npos)
                                        ? std::string_view(full_path)
                                        : std::string_view(full_path).substr(dot + 1u);
      if (ContainsBoundedToken(expr_str, leaf) && state.ctrl.ResolvePath(leaf) == full_path) {
        matched = true;
      }
    }
    if (matched && seen.insert(full_path).second) {
      matched_sigs.push_back(full_path);
    }
  }
  if (matched_sigs.empty()) {
    // Fallback: match leaf names even when current scope is not set to that instance.
    for (const std::string& full_path : visible_sigs) {
      const size_t dot = full_path.rfind('.');
      const std::string_view leaf = (dot == std::string::npos)
                                        ? std::string_view(full_path)
                                        : std::string_view(full_path).substr(dot + 1u);
      if (ContainsBoundedToken(expr_str, leaf) && seen.insert(full_path).second) {
        matched_sigs.push_back(full_path);
      }
    }
  }
  if (matched_sigs.empty()) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format("no matching signal found in watchpoint condition '{}'", expr_text)));
  }

  auto& dbg = state.ctrl.Kernel().Debugger();
  ConditionWatchResult out;
  out.needs_tcl_eval = true;
  out.bp_ids.reserve(matched_sigs.size());
  for (const std::string& sig_path : matched_sigs) {
    auto id = dbg.AddWatchpoint(state.ctrl.Design(), sig_path);
    if (!id.has_value()) {
      for (const uint32_t prev_id : out.bp_ids) {
        (void)dbg.Remove(prev_id);
      }
      return std::unexpected(id.error());
    }
    out.bp_ids.push_back(*id);
  }
  return out;
}

}  // namespace

void RegisterDebugCommands(EngineState& state) {
  Tcl_Interp* interp = state.guard.interp;

  // ::svpp::stop — create/manage line, time, signal-change, and condition breakpoints + callbacks.
  RegisterObjCommand(
      interp, "::svpp::stop",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        auto& dbg = state.ctrl.Kernel().Debugger();
        if (args.size() == 1u || (args.size() == 2u && args[1] == "-show")) {
          std::vector<std::string> lines;
          for (const auto& bp : dbg.Breakpoints()) {
            lines.push_back(fmt::format("#{} {} {}", bp.id, sim::BreakpointKindName(bp.kind),
                                        bp.enabled ? "enabled" : "disabled"));
          }
          SetResultList(ip, lines);
          return TCL_OK;
        }
        if (args[1] == "-delete") {
          if (args.size() != 3u) {
            return ReturnTclErrorMsg(ip, "usage: stop -delete <id|-all>");
          }
          if (args[2] == "-all" || args[2] == "*") {
            for (const auto& bp : dbg.Breakpoints()) {
              state.ctrl.ClearStopAction(bp.id);
            }
            state.owned_stop_action_ids.clear();
            state.linked_breakpoints.clear();
            dbg.Clear();
            return TCL_OK;
          }
          uint32_t id = 0;
          if (!ParseU32Strict(args[2], id)) {
            return ReturnTclErrorMsg(ip, "stop -delete: invalid breakpoint id");
          }
          bool removed_any = false;
          if (auto lit = state.linked_breakpoints.find(id); lit != state.linked_breakpoints.end()) {
            for (const uint32_t linked_id : lit->second) {
              state.ctrl.ClearStopAction(linked_id);
              removed_any = dbg.Remove(linked_id) || removed_any;
            }
            state.linked_breakpoints.erase(lit);
          } else {
            state.ctrl.ClearStopAction(id);
            removed_any = dbg.Remove(id);
          }
          if (!removed_any) {
            return ReturnTclErrorMsg(ip,
                                     fmt::format("stop -delete: unknown breakpoint id '{}'", id));
          }
          return TCL_OK;
        }
        if (args[1] == "-disable" || args[1] == "-enable") {
          if (args.size() != 3u) {
            return ReturnTclErrorMsg(ip, "usage: stop -enable|-disable <id>");
          }
          uint32_t id = 0;
          if (!ParseU32Strict(args[2], id)) {
            return ReturnTclErrorMsg(ip, "stop -enable/-disable: invalid breakpoint id");
          }
          const bool en = (args[1] == "-enable");
          bool updated_any = false;
          if (auto lit = state.linked_breakpoints.find(id); lit != state.linked_breakpoints.end()) {
            for (const uint32_t linked_id : lit->second) {
              updated_any = dbg.SetEnabled(linked_id, en) || updated_any;
            }
          } else {
            updated_any = dbg.SetEnabled(id, en);
          }
          if (!updated_any) {
            return ReturnTclErrorMsg(
                ip, fmt::format("stop {}: unknown breakpoint id '{}'", args[1], id));
          }
          return TCL_OK;
        }

        std::optional<std::string> file;
        std::optional<uint32_t> line;
        std::optional<uint64_t> abs_time;
        std::optional<std::string> watch_sig;
        std::optional<std::string> condition;
        control::StopAction action;
        size_t i = 1u;
        while (i < args.size()) {
          const std::string_view tok = args[i];
          if (tok == "-file") {
            if (i + 1u >= args.size()) {
              return ReturnTclErrorMsg(ip, "stop: -file requires a path");
            }
            file = std::string(args[++i]);
            ++i;
          } else if (tok == "-line") {
            if (i + 1u >= args.size()) {
              return ReturnTclErrorMsg(ip, "stop: -line requires a line number");
            }
            uint32_t ln = 0;
            if (!ParseU32Strict(args[++i], ln) || ln == 0u) {
              return ReturnTclErrorMsg(ip, "stop: invalid -line");
            }
            line = ln;
            ++i;
          } else if (tok == "-time" || tok == "-absolute" || tok == "-abs") {
            ++i;
            if (i >= args.size()) {
              return ReturnTclErrorMsg(ip, fmt::format("stop: {} requires a time argument", tok));
            }
            auto t = ParseTimeTokens(args, i, state.ctrl.Design().timescale);
            if (!t.has_value()) {
              return ReturnTclError(ip, t.error());
            }
            abs_time = *t;
          } else if (tok == "-relative" || tok == "-rel") {
            ++i;
            if (i >= args.size()) {
              return ReturnTclErrorMsg(ip, fmt::format("stop: {} requires a time argument", tok));
            }
            auto t = ParseTimeTokens(args, i, state.ctrl.Design().timescale);
            if (!t.has_value()) {
              return ReturnTclError(ip, t.error());
            }
            const uint64_t now = state.ctrl.Kernel().CurrentTime();
            if (*t > std::numeric_limits<uint64_t>::max() - now) {
              return ReturnTclErrorMsg(ip, "stop -relative: target time overflows uint64");
            }
            abs_time = now + *t;
          } else if (tok == "-change" || tok == "-object") {
            if (i + 1u >= args.size()) {
              return ReturnTclErrorMsg(ip, fmt::format("stop: {} requires a signal path", tok));
            }
            watch_sig = state.ctrl.ResolvePath(args[++i]);
            ++i;
          } else if (tok == "-condition") {
            if (i + 1u >= args.size()) {
              return ReturnTclErrorMsg(ip, "stop: -condition requires an expression");
            }
            condition = std::string(args[++i]);
            ++i;
          } else if (tok == "-command" || tok == "-execute" || tok == "-do") {
            if (i + 1u >= args.size()) {
              return ReturnTclErrorMsg(ip, fmt::format("stop: {} requires a script", tok));
            }
            action.script = std::string(args[++i]);
            ++i;
          } else if (tok == "-continue") {
            action.auto_continue = true;
            ++i;
          } else if (tok == "-skip" || tok == "-ignore") {
            if (i + 1u >= args.size()) {
              return ReturnTclErrorMsg(ip, fmt::format("stop: {} requires a count", tok));
            }
            if (!ParseU64Strict(args[++i], action.skip_count)) {
              return ReturnTclErrorMsg(ip, "stop: invalid -skip count");
            }
            ++i;
          } else {
            return ReturnTclErrorMsg(ip, fmt::format("stop: unknown option '{}'", tok));
          }
        }

        const int kind_count = (abs_time.has_value() ? 1 : 0) + (line.has_value() ? 1 : 0) +
                               (watch_sig.has_value() ? 1 : 0) + (condition.has_value() ? 1 : 0);
        if (kind_count == 0) {
          return ReturnTclErrorMsg(ip,
                                   "stop: specify -time, -line, -change/-object, or -condition");
        }
        if (kind_count > 1) {
          return ReturnTclErrorMsg(ip,
                                   "stop: conflicting breakpoint kinds (specify only one of -time, "
                                   "-line, -change/-object, or -condition)");
        }
        if (line.has_value() && (!file.has_value() || file->empty())) {
          return ReturnTclErrorMsg(ip, "stop: -line requires -file <path>");
        }
        if (file.has_value() && !line.has_value()) {
          return ReturnTclErrorMsg(ip, "stop: -file requires -line <num>");
        }

        std::vector<uint32_t> bp_ids;
        if (abs_time.has_value()) {
          bp_ids.push_back(dbg.AddTimeBreakpoint(*abs_time));
        } else if (line.has_value()) {
          bp_ids.push_back(dbg.AddLineBreakpoint(*file, *line));
        } else if (watch_sig.has_value()) {
          auto r = dbg.AddWatchpoint(state.ctrl.Design(), *watch_sig);
          if (!r.has_value()) {
            return ReturnTclError(ip, r.error());
          }
          bp_ids.push_back(*r);
        } else {
          auto cond_res = RegisterConditionWatchpoint(state, *condition);
          if (!cond_res.has_value()) {
            return ReturnTclError(ip, cond_res.error());
          }
          if (cond_res->needs_tcl_eval) {
            action.condition_expr = *condition;
          }
          bp_ids = std::move(cond_res->bp_ids);
        }

        const bool has_action = !action.script.empty() || !action.condition_expr.empty() ||
                                action.auto_continue || action.skip_count > 0u;
        if (has_action) {
          for (const uint32_t bp_id : bp_ids) {
            state.ctrl.SetStopAction(bp_id, action);
            state.owned_stop_action_ids.push_back(bp_id);
          }
        }
        if (bp_ids.size() > 1u) {
          state.linked_breakpoints[bp_ids.front()] = bp_ids;
        }
        SetResultStr(ip, std::to_string(bp_ids.front()));
        return TCL_OK;
      });
}

}  // namespace svpp::tcl::detail
