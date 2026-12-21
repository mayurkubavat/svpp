/// @file tcl_commands.cpp
/// @brief Canonical `::svpp::*` Tcl object commands backed by `svpp::control::SimController`,
///        `svpp::control::WaveDumpManager`, and `svpp::sim::Kernel`.

#include <fmt/format.h>

#include <cctype>
#include <charconv>
#include <cmath>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "tcl_internal.hpp"

namespace svpp::tcl::detail {

bool ParseU64Strict(std::string_view raw, uint64_t& out) {
  if (raw.find('\0') != std::string_view::npos) {
    return false;
  }
  const std::string_view s = base::TrimAscii(raw);
  if (s.empty() || std::isdigit(static_cast<unsigned char>(s.front())) == 0) {
    return false;
  }
  uint64_t val = 0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val, 10);
  if (ec != std::errc{} || ptr != s.data() + s.size()) {
    return false;
  }
  out = val;
  return true;
}

bool ParseI64Strict(std::string_view raw, int64_t& out) {
  if (raw.find('\0') != std::string_view::npos) {
    return false;
  }
  const std::string_view s = base::TrimAscii(raw);
  if (s.empty() || s.front() == '+') {
    return false;
  }
  if (s.front() == '-') {
    if (s.size() < 2u || std::isdigit(static_cast<unsigned char>(s[1])) == 0) {
      return false;
    }
  } else if (std::isdigit(static_cast<unsigned char>(s.front())) == 0) {
    return false;
  }
  int64_t val = 0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val, 10);
  if (ec != std::errc{} || ptr != s.data() + s.size()) {
    return false;
  }
  out = val;
  return true;
}

bool ParseU32Strict(std::string_view raw, uint32_t& out) {
  uint64_t v = 0;
  if (!ParseU64Strict(raw, v) || v > std::numeric_limits<uint32_t>::max()) {
    return false;
  }
  out = static_cast<uint32_t>(v);
  return true;
}

bool ParseDoubleStrict(std::string_view raw, double& out) {
  if (raw.find('\0') != std::string_view::npos) {
    return false;
  }
  const std::string_view s = base::TrimAscii(raw);
  if (s.empty() || s.front() == '+') {
    return false;
  }
  double val = 0.0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
  if (ec != std::errc{} || ptr != s.data() + s.size() || !std::isfinite(val)) {
    return false;
  }
  out = val;
  return true;
}

Result<uint64_t> ParseTimeTokens(const std::vector<std::string_view>& args, size_t& idx,
                                 ir::TimescaleInfo ts) {
  if (idx >= args.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "missing simulation time argument"));
  }
  const std::string_view first = args[idx];
  if (first.find('\0') != std::string_view::npos) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "simulation time contains embedded NUL"));
  }
  auto is_time_unit = [](std::string_view tok) -> bool {
    const std::string low = base::ToLowerAscii(base::TrimAscii(tok));
    return low == "fs" || low == "ps" || low == "ns" || low == "us" || low == "ms" || low == "s";
  };
  if (idx + 1u < args.size() && is_time_unit(args[idx + 1u])) {
    std::string combined(first);
    combined.push_back(' ');
    combined.append(args[idx + 1u]);
    auto parsed = control::ParseSimTimeTicks(combined, ts);
    if (!parsed.has_value()) {
      return std::unexpected(parsed.error());
    }
    idx += 2u;
    return *parsed;
  }
  auto parsed = control::ParseSimTimeTicks(first, ts);
  if (!parsed.has_value()) {
    return std::unexpected(parsed.error());
  }
  idx += 1u;
  return *parsed;
}

namespace {

bool IsSignedValueLiteralToken(std::string_view tok) noexcept {
  return tok.size() >= 2u && tok.front() == '-' &&
         (std::isdigit(static_cast<unsigned char>(tok[1])) != 0 || tok[1] == '\'');
}

int FinishRunResult(EngineState& state, Tcl_Interp* ip, const Result<sim::RunResult>& r) {
  if (!r.has_value()) {
    return ReturnTclError(ip, r.error());
  }
  const std::string delta_out = state.ctrl.DrainStdoutDelta(*r);
  if (!delta_out.empty()) {
    state.Out() << delta_out;
  }
  state.Out().flush();
  if (state.quit_requested) {
    return TriggerQuitUnwind(ip);
  }
  SetResultStr(ip, control::FormatSimTimeTicks(r->end_time, state.ctrl.Design().timescale));
  return TCL_OK;
}

int CloseWavesAndQuit(EngineState& state, Tcl_Interp* ip, int code) {
  if (auto close_st = state.ctrl.Dumps().CloseAll(); !close_st.has_value()) {
    state.Err() << close_st.error().Format() << '\n';
    state.Err().flush();
    if (code == 0) {
      code = 2;
    }
  }
  state.ctrl.Kernel().RequestStop();
  state.quit_requested = true;
  state.exit_code = code;
  return TriggerQuitUnwind(ip);
}

}  // namespace

void RegisterCanonicalCommands(EngineState& state) {
  Tcl_Interp* interp = state.guard.interp;
  (void)Tcl_EvalEx(interp, "namespace eval ::svpp {}", -1, 0);

  // ::svpp::emit — internal output bridge used by the `puts` wrapper.
  RegisterObjCommand(interp, "::svpp::emit",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       if (args.size() != 4u) {
                         return ReturnTclErrorMsg(
                             ip, "usage: ::svpp::emit <stdout|stderr> <newline:0|1> <text>");
                       }
                       std::ostream& os = (args[1] == "stderr") ? state.Err() : state.Out();
                       os << args[3];
                       if (args[2] == "1") {
                         os << '\n';
                       }
                       os.flush();
                       return TCL_OK;
                     });

  // ::svpp::run [-all] [-abs|-absolute <t>] [-delta [N]] [-step] [duration [unit]]
  RegisterObjCommand(
      interp, "::svpp::run",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        bool has_all = false;
        bool is_abs = false;
        bool is_delta = false;
        bool is_step = false;
        std::optional<uint64_t> ticks;
        uint64_t delta_n = 1u;
        size_t i = 1u;
        while (i < args.size()) {
          const std::string_view tok = args[i];
          if (tok == "-all") {
            has_all = true;
            ++i;
            continue;
          }
          if (tok == "-abs" || tok == "-absolute") {
            is_abs = true;
            ++i;
            continue;
          }
          if (tok == "-delta") {
            is_delta = true;
            ++i;
            if (i < args.size() && !args[i].starts_with('-')) {
              if (!ParseU64Strict(args[i], delta_n) || delta_n == 0u) {
                return ReturnTclErrorMsg(ip,
                                         fmt::format("run -delta: invalid count '{}'", args[i]));
              }
              ++i;
            }
            continue;
          }
          if (tok == "-step") {
            is_step = true;
            ++i;
            continue;
          }
          if (tok.starts_with('-')) {
            return ReturnTclErrorMsg(ip, fmt::format("run: unknown option '{}'", tok));
          }
          if (ticks.has_value()) {
            return ReturnTclErrorMsg(ip, fmt::format("run: unexpected extra argument '{}'", tok));
          }
          auto parsed = ParseTimeTokens(args, i, state.ctrl.Design().timescale);
          if (!parsed.has_value()) {
            return ReturnTclError(ip, parsed.error());
          }
          ticks = *parsed;
        }
        if (is_delta && (has_all || is_abs || is_step || ticks.has_value())) {
          return ReturnTclErrorMsg(ip, "run: -delta cannot be combined with other run modes");
        }
        if (is_step && (has_all || is_abs || is_delta || ticks.has_value())) {
          return ReturnTclErrorMsg(ip, "run: -step cannot be combined with other run modes");
        }
        if (has_all && (is_abs || ticks.has_value())) {
          return ReturnTclErrorMsg(ip, "run: -all cannot be combined with -abs or a time duration");
        }
        if (is_abs && !ticks.has_value()) {
          return ReturnTclErrorMsg(ip, "run: -abs requires a target time");
        }
        if (is_step) {
          return FinishRunResult(state, ip,
                                 state.ctrl.StepTime(1u, MakeStopCallback(state, ip),
                                                     MakeStopConditionCallback(state, ip)));
        }
        if (is_delta) {
          return FinishRunResult(state, ip, state.ctrl.StepDelta(delta_n));
        }
        return FinishRunResult(state, ip,
                               state.ctrl.RunWithActions(ticks, is_abs, MakeStopCallback(state, ip),
                                                         MakeStopConditionCallback(state, ip)));
      });

  // ::svpp::step [-delta] [-over] [N]
  RegisterObjCommand(
      interp, "::svpp::step",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        bool delta = false;
        bool has_count = false;
        uint64_t count = 1u;
        for (size_t i = 1u; i < args.size(); ++i) {
          if (args[i] == "-delta" || args[i] == "delta") {
            delta = true;
            continue;
          }
          if (args[i] == "-over") {
            // Treat step-over identically to time-slot step.
            continue;
          }
          if (args[i].starts_with('-')) {
            return ReturnTclErrorMsg(ip, fmt::format("step: unknown option '{}'", args[i]));
          }
          if (has_count) {
            return ReturnTclErrorMsg(ip,
                                     fmt::format("step: unexpected extra argument '{}'", args[i]));
          }
          if (!ParseU64Strict(args[i], count) || count == 0u) {
            return ReturnTclErrorMsg(ip, fmt::format("step: invalid argument '{}'", args[i]));
          }
          has_count = true;
        }
        const auto r = delta ? state.ctrl.StepDelta(count)
                             : state.ctrl.StepTime(count, MakeStopCallback(state, ip),
                                                   MakeStopConditionCallback(state, ip));
        return FinishRunResult(state, ip, r);
      });

  // ::svpp::time [-raw]
  RegisterObjCommand(
      interp, "::svpp::time",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        if (args.size() > 2u) {
          return ReturnTclErrorMsg(ip, "usage: time [-raw]");
        }
        const uint64_t now = state.ctrl.Kernel().CurrentTime();
        if (args.size() == 2u) {
          if (args[1] != "-raw") {
            return ReturnTclErrorMsg(ip, fmt::format("time: unknown option '{}'", args[1]));
          }
          SetResultStr(ip, std::to_string(now));
        } else {
          SetResultStr(ip, control::FormatSimTimeTicks(now, state.ctrl.Design().timescale));
        }
        return TCL_OK;
      });

  // ::svpp::finish [code]
  RegisterObjCommand(interp, "::svpp::finish",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       int code = 0;
                       if (args.size() > 2u) {
                         return ReturnTclErrorMsg(ip, "usage: finish [code]");
                       }
                       if (args.size() == 2u) {
                         int64_t v = 0;
                         if (!ParseI64Strict(args[1], v) || v < std::numeric_limits<int>::min() ||
                             v > std::numeric_limits<int>::max()) {
                           return ReturnTclErrorMsg(
                               ip, fmt::format("finish: invalid exit code '{}'", args[1]));
                         }
                         code = static_cast<int>(v);
                       }
                       state.ctrl.Kernel().RequestFinish();
                       return CloseWavesAndQuit(state, ip, code);
                     });

  // ::svpp::quit [-f|-force] [-code N | code]
  RegisterObjCommand(
      interp, "::svpp::quit",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        int code = 0;
        bool has_code = false;
        for (size_t i = 1u; i < args.size(); ++i) {
          const std::string_view tok = args[i];
          if (tok == "-f" || tok == "-force") {
            continue;
          }
          std::string_view code_tok = tok;
          if (tok == "-code") {
            if (i + 1u >= args.size()) {
              return ReturnTclErrorMsg(ip, "quit: -code requires an integer exit code");
            }
            code_tok = args[++i];
          } else if (tok.starts_with('-') && !IsSignedValueLiteralToken(tok)) {
            return ReturnTclErrorMsg(ip, fmt::format("quit: unknown option '{}'", tok));
          }
          if (has_code) {
            return ReturnTclErrorMsg(ip,
                                     fmt::format("quit: unexpected extra argument '{}'", code_tok));
          }
          int64_t v = 0;
          if (!ParseI64Strict(code_tok, v) || v < std::numeric_limits<int>::min() ||
              v > std::numeric_limits<int>::max()) {
            return ReturnTclErrorMsg(ip, fmt::format("quit: invalid exit code '{}'", code_tok));
          }
          code = static_cast<int>(v);
          has_code = true;
        }
        return CloseWavesAndQuit(state, ip, code);
      });

  // ::svpp::get [-radix <r>] <signal>
  RegisterObjCommand(
      interp, "::svpp::get",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        control::SignalRadix radix = control::SignalRadix::kDefault;
        std::string_view target;
        bool after_dd = false;
        for (size_t i = 1u; i < args.size(); ++i) {
          const std::string_view tok = args[i];
          if (after_dd) {
            if (!target.empty()) {
              return ReturnTclErrorMsg(ip, "get: expected exactly one signal target");
            }
            target = tok;
            continue;
          }
          if (tok == "-radix" || tok == "-r") {
            if (i + 1u >= args.size()) {
              return ReturnTclErrorMsg(ip, "get: -radix requires a radix name");
            }
            auto r = control::ParseSignalRadix(args[++i]);
            if (!r.has_value()) {
              return ReturnTclError(ip, r.error());
            }
            radix = *r;
          } else if (tok == "-hex") {
            radix = control::SignalRadix::kHex;
          } else if (tok == "-bin") {
            radix = control::SignalRadix::kBin;
          } else if (tok == "-dec") {
            radix = control::SignalRadix::kDec;
          } else if (tok == "-oct") {
            radix = control::SignalRadix::kOct;
          } else if (tok == "-signed") {
            radix = control::SignalRadix::kSigned;
          } else if (tok == "-unsigned") {
            radix = control::SignalRadix::kUnsigned;
          } else if (tok == "-ascii") {
            radix = control::SignalRadix::kAscii;
          } else if (tok == "--") {
            after_dd = true;
          } else if (!tok.starts_with('-')) {
            if (!target.empty()) {
              return ReturnTclErrorMsg(ip, "get: expected exactly one signal target");
            }
            target = tok;
          } else {
            return ReturnTclErrorMsg(ip, fmt::format("get: unknown option '{}'", tok));
          }
        }
        if (target.empty()) {
          return ReturnTclErrorMsg(
              ip, "usage: get [-radix hex|bin|oct|dec|signed|unsigned|ascii] <sig>");
        }
        auto rd = state.ctrl.GetSignal(target, radix);
        if (!rd.has_value()) {
          return ReturnTclError(ip, rd.error());
        }
        SetResultStr(ip, rd->formatted);
        return TCL_OK;
      });

  // ::svpp::force [-freeze|-drive|-deposit] <sig> [=] <val> [-after <t>] [-cancel <t>] [-repeat
  // <t>]
  RegisterObjCommand(
      interp, "::svpp::force",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        control::ForceMode mode = control::ForceMode::kFreeze;
        std::optional<uint64_t> after_t;
        std::optional<uint64_t> cancel_t;
        std::optional<uint64_t> repeat_t;
        std::vector<std::string_view> pos;
        size_t i = 1u;
        while (i < args.size()) {
          const std::string_view tok = args[i];
          if (tok == "-freeze" || tok == "-drive") {
            mode = control::ForceMode::kFreeze;
            ++i;
            continue;
          }
          if (tok == "-deposit") {
            mode = control::ForceMode::kDeposit;
            ++i;
            continue;
          }
          if (tok == "-after") {
            ++i;
            if (i >= args.size()) {
              return ReturnTclErrorMsg(ip, "force: -after requires a time argument");
            }
            auto t = ParseTimeTokens(args, i, state.ctrl.Design().timescale);
            if (!t.has_value()) {
              return ReturnTclError(ip, t.error());
            }
            after_t = *t;
            continue;
          }
          if (tok == "-cancel") {
            ++i;
            if (i >= args.size()) {
              return ReturnTclErrorMsg(ip, "force: -cancel requires a time argument");
            }
            auto t = ParseTimeTokens(args, i, state.ctrl.Design().timescale);
            if (!t.has_value()) {
              return ReturnTclError(ip, t.error());
            }
            cancel_t = *t;
            continue;
          }
          if (tok == "-repeat") {
            ++i;
            if (i >= args.size()) {
              return ReturnTclErrorMsg(ip, "force: -repeat requires a time argument");
            }
            auto t = ParseTimeTokens(args, i, state.ctrl.Design().timescale);
            if (!t.has_value()) {
              return ReturnTclError(ip, t.error());
            }
            repeat_t = *t;
            continue;
          }
          if (tok == "=") {
            ++i;
            continue;
          }
          if (tok == "--") {
            for (++i; i < args.size(); ++i) {
              pos.push_back(args[i]);
            }
            break;
          }
          if (tok.starts_with('-')) {
            if (pos.size() == 1u && IsSignedValueLiteralToken(tok)) {
              pos.push_back(tok);
              ++i;
              continue;
            }
            return ReturnTclErrorMsg(ip, fmt::format("force: unknown option '{}'", tok));
          }
          pos.push_back(tok);
          ++i;
        }
        if (pos.size() != 2u) {
          return ReturnTclErrorMsg(
              ip, "usage: force [-freeze|-deposit] <sig> <val> [-after <t>] [-cancel <t>]");
        }
        if (auto st = state.ctrl.ApplyForce(pos[0], pos[1], mode, after_t, cancel_t, repeat_t);
            !st.has_value()) {
          return ReturnTclError(ip, st.error());
        }
        return TCL_OK;
      });

  // ::svpp::deposit <sig> [=] <val>
  RegisterObjCommand(
      interp, "::svpp::deposit",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        std::vector<std::string_view> pos;
        for (size_t i = 1u; i < args.size(); ++i) {
          const std::string_view tok = args[i];
          if (tok == "=") {
            continue;
          }
          if (tok == "--") {
            for (++i; i < args.size(); ++i) {
              pos.push_back(args[i]);
            }
            break;
          }
          if (tok.starts_with('-')) {
            if (pos.size() == 1u && IsSignedValueLiteralToken(tok)) {
              pos.push_back(tok);
              continue;
            }
            return ReturnTclErrorMsg(ip, fmt::format("deposit: unknown option '{}'", tok));
          }
          pos.push_back(tok);
        }
        if (pos.size() != 2u) {
          return ReturnTclErrorMsg(ip, "usage: deposit <sig> <val>");
        }
        if (auto st = state.ctrl.ApplyForce(pos[0], pos[1], control::ForceMode::kDeposit);
            !st.has_value()) {
          return ReturnTclError(ip, st.error());
        }
        return TCL_OK;
      });

  // ::svpp::release [-all] <sig>
  RegisterObjCommand(interp, "::svpp::release",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       std::string_view target;
                       if (args.size() == 2u) {
                         if (args[1] == "-all") {
                           target = "*";
                         } else if (!args[1].starts_with('-')) {
                           target = args[1];
                         } else {
                           return ReturnTclErrorMsg(
                               ip, fmt::format("release: unknown option '{}'", args[1]));
                         }
                       } else if (args.size() == 3u && args[1] == "--") {
                         target = args[2];
                       } else {
                         return ReturnTclErrorMsg(ip, "usage: release <sig|-all>");
                       }
                       if (auto st = state.ctrl.Release(target); !st.has_value()) {
                         return ReturnTclError(ip, st.error());
                       }
                       return TCL_OK;
                     });

  // ::svpp::forces
  RegisterObjCommand(interp, "::svpp::forces",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       if (args.size() != 1u) {
                         return ReturnTclErrorMsg(ip, "usage: forces");
                       }
                       std::vector<std::string> items;
                       for (const auto& f : state.ctrl.Kernel().ActiveForces()) {
                         if (!state.ctrl.Design().IsSignalDebugAllowed(f.id)) {
                           continue;
                         }
                         items.push_back(fmt::format("{}={}", f.path, f.value));
                       }
                       SetResultList(ip, items);
                       return TCL_OK;
                     });

  // ::svpp::scope [-up|-cd <path>|<path>]
  RegisterObjCommand(interp, "::svpp::scope",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       if (args.size() == 1u) {
                         SetResultStr(ip, state.ctrl.CurrentScope());
                         return TCL_OK;
                       }
                       if (args[1] == "-up") {
                         if (args.size() != 2u) {
                           return ReturnTclErrorMsg(ip, "usage: scope -up");
                         }
                         SetResultStr(ip, state.ctrl.ScopeUp());
                         return TCL_OK;
                       }
                       std::string_view target;
                       if (args[1] == "-cd") {
                         if (args.size() != 3u) {
                           return ReturnTclErrorMsg(ip, "usage: scope -cd <path>");
                         }
                         target = args[2];
                       } else if (!args[1].starts_with('-') && args.size() == 2u) {
                         target = args[1];
                       } else if (args[1].starts_with('-')) {
                         return ReturnTclErrorMsg(
                             ip, fmt::format("scope: unknown option '{}'", args[1]));
                       } else {
                         return ReturnTclErrorMsg(ip, "usage: scope [-up|-cd <path>|<path>]");
                       }
                       auto sc = state.ctrl.SetScope(target);
                       if (!sc.has_value()) {
                         return ReturnTclError(ip, sc.error());
                       }
                       SetResultStr(ip, *sc);
                       return TCL_OK;
                     });

  // ::svpp::find [-scopes|-signals|-instances] [-scoped] [-r] [--] [glob]
  RegisterObjCommand(
      interp, "::svpp::find",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        bool want_scopes = false;
        bool want_signals = false;
        bool scoped = false;
        bool has_glob = false;
        bool after_dd = false;
        std::string_view glob = "*";
        for (size_t i = 1u; i < args.size(); ++i) {
          const std::string_view tok = args[i];
          if (after_dd) {
            if (has_glob) {
              return ReturnTclErrorMsg(ip, fmt::format("find: unexpected extra pattern '{}'", tok));
            }
            glob = tok;
            has_glob = true;
            continue;
          }
          if (tok == "--") {
            after_dd = true;
            continue;
          }
          if (tok == "-scopes" || tok == "-instances") {
            want_scopes = true;
            continue;
          }
          if (tok == "-signals" || tok == "-variables") {
            want_signals = true;
            continue;
          }
          if (tok == "-scoped") {
            scoped = true;
            continue;
          }
          if (tok == "-r") {
            // Recursive traversal is default; preserve `scoped` if already set.
            continue;
          }
          if (tok.starts_with('-')) {
            return ReturnTclErrorMsg(ip, fmt::format("find: unknown option '{}'", tok));
          }
          if (!want_scopes && !want_signals && !has_glob &&
              (tok == "instances" || tok == "scopes")) {
            want_scopes = true;
            continue;
          }
          if (!want_scopes && !want_signals && !has_glob && (tok == "signals" || tok == "nets")) {
            want_signals = true;
            continue;
          }
          if (has_glob) {
            return ReturnTclErrorMsg(ip, fmt::format("find: unexpected extra pattern '{}'", tok));
          }
          glob = tok;
          has_glob = true;
        }
        if (!want_scopes && !want_signals) {
          want_signals = true;
        }
        std::vector<std::string> res;
        if (want_scopes) {
          auto s = state.ctrl.FindScopes(glob, scoped);
          res.insert(res.end(), std::make_move_iterator(s.begin()),
                     std::make_move_iterator(s.end()));
        }
        if (want_signals) {
          auto s = state.ctrl.FindSignals(glob, scoped);
          res.insert(res.end(), std::make_move_iterator(s.begin()),
                     std::make_move_iterator(s.end()));
        }
        SetResultList(ip, res);
        return TCL_OK;
      });

  // ::svpp::describe <obj>
  RegisterObjCommand(interp, "::svpp::describe",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       if (args.size() != 2u) {
                         return ReturnTclErrorMsg(ip, "usage: describe <object>");
                       }
                       auto d = state.ctrl.DescribeObject(args[1]);
                       if (!d.has_value()) {
                         return ReturnTclError(ip, d.error());
                       }
                       SetResultStr(ip, *d);
                       return TCL_OK;
                     });

  // ::svpp::drivers / ::svpp::loads <sig>
  auto reg_conn = [&](const char* cmd_name, bool want_drivers) {
    RegisterObjCommand(
        interp, cmd_name,
        [&state, want_drivers](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
          if (args.size() != 2u) {
            return ReturnTclErrorMsg(ip, "usage: drivers|loads <signal>");
          }
          const std::string resolved = state.ctrl.ResolvePath(args[1]);
          const auto sid = state.ctrl.Design().FindSignal(resolved);
          if (!sid.has_value()) {
            return ReturnTclError(ip, Error::Make(ErrorCode::kSignalNotFound,
                                                  fmt::format("unknown signal '{}'", args[1])));
          }
          if (!state.ctrl.Design().IsSignalDebugAllowed(*sid)) {
            return ReturnTclError(
                ip, Error::Make(ErrorCode::kRuntime,
                                "signal access denied by IEEE 1735 IP protection debug rights"));
          }
          const auto rep = state.ctrl.Kernel().TraceSignalDriversAndLoads(resolved);
          const auto& edges = want_drivers ? rep.drivers : rep.loads;
          std::vector<std::string> out;
          out.reserve(edges.size());
          for (const auto& e : edges) {
            out.push_back(fmt::format("{} ({}) @ {}", e.scope_path, e.process_kind, e.source_loc));
          }
          SetResultList(ip, out);
          return TCL_OK;
        });
  };
  reg_conn("::svpp::drivers", true);
  reg_conn("::svpp::loads", false);

  // ::svpp::stack
  RegisterObjCommand(interp, "::svpp::stack",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       if (args.size() != 1u) {
                         return ReturnTclErrorMsg(ip, "usage: stack");
                       }
                       SetResultStr(ip, state.ctrl.Kernel().InspectHungProcesses().ToText());
                       return TCL_OK;
                     });

  // ::svpp::profile
  RegisterObjCommand(interp, "::svpp::profile",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       if (args.size() != 1u) {
                         return ReturnTclErrorMsg(ip, "usage: profile");
                       }
                       SetResultStr(ip, state.ctrl.Kernel().CaptureProfileReport().ToText());
                       return TCL_OK;
                     });

  RegisterDebugCommands(state);
  RegisterWaveAndSubsystemCommands(state);
}

}  // namespace svpp::tcl::detail
