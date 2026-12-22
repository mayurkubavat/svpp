/// @file cli_interactive.cpp
/// @brief Interactive simulation debugger REPL (`sv++ -i`) supporting stepping, breakpoints,
///        watchpoints, force/deposit/release, checkpoints, and VCD/FST export (`apps/svpp`).

#include <fmt/format.h>
#ifdef _WIN32
#include <io.h>

#include <cstdio>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_internal.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/sim/checkpoint.hpp"
#include "svpp/wavedb/fst.hpp"

namespace svpp::cli {

namespace {

std::vector<std::string> SplitCommandTokens(std::string_view line) {
  std::vector<std::string> toks;
  size_t i = 0;
  const size_t n = line.size();
  while (i < n) {
    while (i < n && std::isspace(static_cast<unsigned char>(line[i])) != 0) {
      ++i;
    }
    if (i >= n || line[i] == '#') {
      break;
    }
    std::string tok;
    if (line[i] == '"' || line[i] == '\'') {
      const char q = line[i++];
      while (i < n && line[i] != q) {
        tok.push_back(line[i++]);
      }
      if (i < n) {
        ++i;
      }
    } else {
      while (i < n && std::isspace(static_cast<unsigned char>(line[i])) == 0) {
        tok.push_back(line[i++]);
      }
    }
    if (!tok.empty()) {
      toks.push_back(std::move(tok));
    }
  }
  return toks;
}

svpp::Result<svpp::Logic4> ParseCliLogicLiteral(std::string_view raw, uint32_t width,
                                                bool is_signed) {
  if (raw.empty()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption, "empty value"));
  }
  if (raw.find('\'') != std::string_view::npos) {
    auto lv = svpp::Logic4::ParseSvLiteral(raw);
    if (!lv.has_value()) {
      return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                               fmt::format("invalid SV literal '{}'", raw)));
    }
    return lv->Resize(width, is_signed);
  }
  if (raw == "x" || raw == "X") {
    return svpp::Logic4::AllX(width, is_signed);
  }
  if (raw == "z" || raw == "Z") {
    return svpp::Logic4::AllZ(width, is_signed);
  }
  const std::string s(raw);
  char* end = nullptr;
  errno = 0;
  const long long v = std::strtoll(s.c_str(), &end, 0);
  if (end == s.c_str() || *end != '\0' || errno == ERANGE) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption, fmt::format("invalid value '{}'", raw)));
  }
  return svpp::Logic4::FromI64(width, static_cast<int64_t>(v), is_signed);
}

void PrintInteractiveHelp(std::ostream& out) {
  out << "Interactive sv++ commands:\n"
      << "  run [time]                Run until completion, breakpoint, or +time\n"
      << "  step [n]                  Step n simulation time slots (default 1)\n"
      << "  step delta [n]            Step n delta cycles (default 1)\n"
      << "  break <file:line|@time>   Add line or time breakpoint\n"
      << "  watch <sig> [== val]      Add signal watchpoint (optional value filter)\n"
      << "  breakpoints               List all breakpoints and watchpoints\n"
      << "  enable <id> / disable <id> Enable or disable breakpoint\n"
      << "  delete <id>               Remove breakpoint by id\n"
      << "  force <sig> <val>         Force signal to value until released\n"
      << "  release <sig>             Release forced signal\n"
      << "  deposit <sig> <val>       One-shot deposit into signal\n"
      << "  examine|print <sig>       Print signal value and force state\n"
      << "  signals [filter]          List signals matching glob (default *)\n"
      << "  scopes                    List design hierarchy scopes\n"
      << "  save <ckpt>               Save deterministic checkpoint to file\n"
      << "  restart <ckpt>            Restore checkpoint from file\n"
      << "  wave <file.vcd|file.fst>  Export recorded waveform to VCD or FST\n"
      << "  help                      Show this help\n"
      << "  quit                      Exit interactive console\n";
}

void EmitRunDeltaStdout(std::ostream& out, const svpp::sim::RunResult& res, size_t& printed_len) {
  if (res.stdout_text.size() > printed_len) {
    out << res.stdout_text.substr(printed_len);
    printed_len = res.stdout_text.size();
  }
  const auto& ev = res.stop_event;
  out << fmt::format("[t={} d={}] stop={} ({})\n", res.end_time, ev.delta,
                     svpp::sim::StopReasonName(ev.reason), ev.detail);
}

}  // namespace

int RunInteractiveConsole(svpp::ir::SimDesign& design, svpp::sim::Kernel& kernel,
                          svpp::wavedb::WaveDb& wavedb, std::istream& in, std::ostream& out) {
#ifdef _WIN32
  const bool interactive_tty = (::_isatty(::_fileno(stdin)) != 0);
#else
  const bool interactive_tty = (::isatty(STDIN_FILENO) != 0);
#endif
  size_t printed_stdout_len = 0;
  std::optional<svpp::sim::RunResult> last_result;

  if (interactive_tty) {
    out << fmt::format("sv++ {} interactive console (type 'help' for commands)\n", kSvppVersion);
  }

  std::string line;
  while (true) {
    if (interactive_tty) {
      out << "sv++> " << std::flush;
    }
    if (!std::getline(in, line)) {
      break;
    }
    const std::vector<std::string> toks = SplitCommandTokens(line);
    if (toks.empty()) {
      continue;
    }
    const std::string& cmd = toks[0];

    if (cmd == "quit" || cmd == "exit" || cmd == "q") {
      break;
    }
    if (cmd == "help" || cmd == "?") {
      PrintInteractiveHelp(out);
      out.flush();
      continue;
    }

    if (cmd == "run" || cmd == "continue" || cmd == "c") {
      svpp::Result<svpp::sim::RunResult> res = svpp::sim::RunResult{};
      if (toks.size() >= 2u) {
        auto dur = ParseCliU64("run", toks[1]);
        if (!dur.has_value()) {
          out << "error: " << dur.error().Format() << '\n';
          out.flush();
          continue;
        }
        res = kernel.RunFor(*dur);
      } else {
        res = kernel.Run();
      }
      if (!res.has_value()) {
        out << "error: " << res.error().Format() << '\n';
      } else {
        EmitRunDeltaStdout(out, *res, printed_stdout_len);
        last_result = std::move(*res);
      }
      out.flush();
      continue;
    }

    if (cmd == "step" || cmd == "s") {
      svpp::Result<svpp::sim::RunResult> res = svpp::sim::RunResult{};
      if (toks.size() >= 2u && (toks[1] == "delta" || toks[1] == "d")) {
        uint64_t n = 1u;
        if (toks.size() >= 3u) {
          auto parsed = ParseCliU64("step delta", toks[2]);
          if (!parsed.has_value()) {
            out << "error: " << parsed.error().Format() << '\n';
            out.flush();
            continue;
          }
          n = std::max<uint64_t>(1u, *parsed);
        }
        res = kernel.StepDelta(n);
      } else {
        uint64_t n = 1u;
        if (toks.size() >= 2u) {
          auto parsed = ParseCliU64("step", toks[1]);
          if (!parsed.has_value()) {
            out << "error: " << parsed.error().Format() << '\n';
            out.flush();
            continue;
          }
          n = std::max<uint64_t>(1u, *parsed);
        }
        res = kernel.StepTime(n);
      }
      if (!res.has_value()) {
        out << "error: " << res.error().Format() << '\n';
      } else {
        EmitRunDeltaStdout(out, *res, printed_stdout_len);
        last_result = std::move(*res);
      }
      out.flush();
      continue;
    }

    if (cmd == "break" || cmd == "b") {
      if (toks.size() < 2u) {
        out << "usage: break <file:line|@time>\n";
      } else if (toks[1][0] == '@') {
        auto t = ParseCliU64("break @time", std::string_view(toks[1]).substr(1u));
        if (!t.has_value()) {
          out << "error: " << t.error().Format() << '\n';
        } else {
          const uint32_t id = kernel.Debugger().AddTimeBreakpoint(*t);
          out << fmt::format("breakpoint #{} set at @{}\n", id, *t);
        }
      } else {
        const size_t colon = toks[1].rfind(':');
        if (colon == std::string::npos || colon == 0u || colon + 1u >= toks[1].size()) {
          out << "error: expected <file:line> or <@time>\n";
        } else {
          const std::string file = toks[1].substr(0, colon);
          auto ln = ParseCliU32("break line", std::string_view(toks[1]).substr(colon + 1u));
          if (!ln.has_value()) {
            out << "error: " << ln.error().Format() << '\n';
          } else {
            const uint32_t id = kernel.Debugger().AddLineBreakpoint(file, *ln);
            out << fmt::format("breakpoint #{} set at {}:{}\n", id, file, *ln);
          }
        }
      }
      out.flush();
      continue;
    }

    if (cmd == "watch" || cmd == "w") {
      if (toks.size() < 2u) {
        out << "usage: watch <sig> [== val]\n";
      } else {
        const std::string& sig_path = toks[1];
        std::optional<svpp::Logic4> match_val;
        bool ok = true;
        if (toks.size() >= 4u && toks[2] == "==") {
          const auto sid = design.FindSignal(sig_path);
          if (!sid.has_value()) {
            out << fmt::format("error: unknown signal '{}'\n", sig_path);
            ok = false;
          } else {
            const auto& meta = design.signals[sid->Index()];
            auto lv = ParseCliLogicLiteral(toks[3], meta.width, meta.is_signed);
            if (!lv.has_value()) {
              out << "error: " << lv.error().Format() << '\n';
              ok = false;
            } else {
              match_val = std::move(*lv);
            }
          }
        }
        if (ok) {
          auto id = kernel.Debugger().AddWatchpoint(design, sig_path, std::move(match_val));
          if (!id.has_value()) {
            out << "error: " << id.error().Format() << '\n';
          } else {
            out << fmt::format("watchpoint #{} set on {}\n", *id, sig_path);
          }
        }
      }
      out.flush();
      continue;
    }

    if (cmd == "breakpoints" || cmd == "bp") {
      const auto& bps = kernel.Debugger().Breakpoints();
      if (bps.empty()) {
        out << "no breakpoints\n";
      } else {
        for (const auto& bp : bps) {
          std::string target;
          if (bp.kind == svpp::sim::BreakpointKind::kLine) {
            target = fmt::format("{}:{}", bp.file, bp.line);
          } else if (bp.kind == svpp::sim::BreakpointKind::kTime) {
            target = fmt::format("@{}", bp.target_time);
          } else {
            target = bp.signal_path;
            if (bp.match_value.has_value()) {
              target += " == " + bp.match_value->FormatCompactSv();
            }
          }
          out << fmt::format("#{} {} {} hits={} {}\n", bp.id,
                             svpp::sim::BreakpointKindName(bp.kind),
                             bp.enabled ? "enabled" : "disabled", bp.hit_count, target);
        }
      }
      out.flush();
      continue;
    }

    if (cmd == "enable" || cmd == "disable") {
      if (toks.size() < 2u) {
        out << fmt::format("usage: {} <id>\n", cmd);
      } else {
        auto id = ParseCliU32(cmd, toks[1]);
        if (!id.has_value()) {
          out << "error: " << id.error().Format() << '\n';
        } else {
          const bool ok = kernel.Debugger().SetEnabled(*id, cmd == "enable");
          out << (ok ? fmt::format("breakpoint #{} {}d\n", *id, cmd)
                     : fmt::format("error: unknown breakpoint #{}\n", *id));
        }
      }
      out.flush();
      continue;
    }

    if (cmd == "delete" || cmd == "del") {
      if (toks.size() < 2u) {
        out << "usage: delete <id>\n";
      } else {
        auto id = ParseCliU32(cmd, toks[1]);
        if (!id.has_value()) {
          out << "error: " << id.error().Format() << '\n';
        } else {
          const bool ok = kernel.Debugger().Remove(*id);
          out << (ok ? fmt::format("deleted breakpoint #{}\n", *id)
                     : fmt::format("error: unknown breakpoint #{}\n", *id));
        }
      }
      out.flush();
      continue;
    }

    if (cmd == "force" || cmd == "deposit") {
      if (toks.size() < 3u) {
        out << fmt::format("usage: {} <sig> <val>\n", cmd);
      } else {
        const auto sid = design.FindSignal(toks[1]);
        if (!sid.has_value()) {
          out << fmt::format("error: unknown signal '{}'\n", toks[1]);
        } else {
          const auto& meta = design.signals[sid->Index()];
          auto lv = ParseCliLogicLiteral(toks[2], meta.width, meta.is_signed);
          if (!lv.has_value()) {
            out << "error: " << lv.error().Format() << '\n';
          } else {
            auto st = (cmd == "force") ? kernel.ForceSignal(toks[1], *lv)
                                       : kernel.DepositSignal(toks[1], *lv);
            if (!st.has_value()) {
              out << "error: " << st.error().Format() << '\n';
            } else {
              out << fmt::format("{} {} = {}\n", cmd, toks[1], lv->FormatCompactSv());
            }
          }
        }
      }
      out.flush();
      continue;
    }

    if (cmd == "release") {
      if (toks.size() < 2u) {
        out << "usage: release <sig>\n";
      } else {
        auto st = kernel.ReleaseSignal(toks[1]);
        if (!st.has_value()) {
          out << "error: " << st.error().Format() << '\n';
        } else {
          out << fmt::format("released {}\n", toks[1]);
        }
      }
      out.flush();
      continue;
    }

    if (cmd == "examine" || cmd == "print" || cmd == "p") {
      if (toks.size() < 2u) {
        out << "usage: examine <sig>\n";
      } else {
        const auto sid = design.FindSignal(toks[1]);
        if (!sid.has_value()) {
          out << fmt::format("error: unknown signal '{}'\n", toks[1]);
        } else {
          const auto eff = kernel.State().ReadEffective(*sid);
          const bool forced = kernel.State().IsForced(*sid);
          const std::string vs = eff.has_value() ? eff->FormatCompactSv() : "unknown";
          if (forced) {
            const auto drv = kernel.State().ReadDriven(*sid);
            out << fmt::format("{} = {} [FORCED; driven={}] (t={})\n", toks[1], vs,
                               drv.has_value() ? drv->FormatCompactSv() : "unknown",
                               kernel.CurrentTime());
          } else {
            out << fmt::format("{} = {} (t={})\n", toks[1], vs, kernel.CurrentTime());
          }
        }
      }
      out.flush();
      continue;
    }

    if (cmd == "signals") {
      const std::string_view pat = (toks.size() >= 2u) ? std::string_view(toks[1]) : "*";
      size_t count = 0;
      for (const auto& s : design.signals) {
        if (!svpp::wavedb::MatchGlob(pat, s.full_path)) {
          continue;
        }
        const auto eff = kernel.State().ReadEffective(s.id);
        out << fmt::format("{} [{}b] = {}{}\n", s.full_path, s.width,
                           eff.has_value() ? eff->FormatCompactSv() : "unknown",
                           kernel.State().IsForced(s.id) ? " [FORCED]" : "");
        ++count;
      }
      if (count == 0u) {
        out << fmt::format("no signals matching '{}'\n", pat);
      }
      out.flush();
      continue;
    }

    if (cmd == "scopes") {
      for (const auto& sc : design.scopes) {
        out << fmt::format("{} ({})\n", sc.full_path, sc.module_name);
      }
      out.flush();
      continue;
    }

    if (cmd == "save") {
      if (toks.size() < 2u) {
        out << "usage: save <ckpt>\n";
      } else {
        auto st = kernel.SaveCheckpoint(toks[1]);
        if (!st.has_value()) {
          out << "error: " << st.error().Format() << '\n';
        } else {
          out << fmt::format("saved checkpoint '{}' at t={}\n", toks[1], kernel.CurrentTime());
        }
      }
      out.flush();
      continue;
    }

    if (cmd == "restart") {
      if (toks.size() < 2u) {
        out << "usage: restart <ckpt>\n";
      } else {
        auto st = kernel.LoadCheckpoint(toks[1]);
        if (!st.has_value()) {
          out << "error: " << st.error().Format() << '\n';
        } else {
          printed_stdout_len = 0;
          out << fmt::format("restarted checkpoint '{}' at t={}\n", toks[1], kernel.CurrentTime());
        }
      }
      out.flush();
      continue;
    }

    if (cmd == "wave") {
      if (toks.size() < 2u) {
        out << "usage: wave <file.vcd|file.fst>\n";
      } else {
        const std::filesystem::path wp(toks[1]);
        const std::string ext = svpp::base::ToLowerAscii(wp.extension().string());
        svpp::wavedb::FstDumpFilter filter;
        filter.timescale_exp = static_cast<int8_t>(design.timescale.precision_exp);
        auto st = (ext == ".fst") ? wavedb.WriteFst(wp, filter) : wavedb.WriteVcd(wp, filter);
        if (!st.has_value()) {
          out << "error: " << st.error().Format() << '\n';
        } else {
          out << fmt::format("wrote waveform '{}' ({} signals)\n", wp.string(),
                             wavedb.Signals().size());
        }
      }
      out.flush();
      continue;
    }

    out << fmt::format("unknown command '{}' (type 'help')\n", cmd);
    out.flush();
  }
  if (last_result.has_value()) {
    const RunOutcome outcome = ClassifyRun(design, *last_result);
    return ExitCodeForRun(outcome, /*strict_time_limit_hit=*/false);
  }
  return 0;
}

}  // namespace svpp::cli
