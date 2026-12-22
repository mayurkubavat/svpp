/// @file sim_controller_script.cpp
/// @brief Tcl-free line-oriented simulation command and script executor for
///        `svpp::control::SimController` (shared by CLI fallback and MCP `sim_script`).

#include <fmt/format.h>

#include <cctype>
#include <charconv>
#include <filesystem>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "svpp/control/sim_controller.hpp"

namespace svpp::control {

namespace {

Result<std::vector<std::string>> SplitLineTokens(std::string_view line) {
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
    if (line[i] == '"') {
      ++i;
      bool closed = false;
      while (i < n) {
        if (line[i] == '\\' && i + 1u < n && (line[i + 1u] == '"' || line[i + 1u] == '\\')) {
          tok.push_back(line[i + 1u]);
          i += 2u;
          continue;
        }
        if (line[i] == '"') {
          ++i;
          closed = true;
          break;
        }
        tok.push_back(line[i++]);
      }
      if (!closed) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, "unterminated double-quoted string"));
      }
      toks.push_back(std::move(tok));
    } else {
      while (i < n && std::isspace(static_cast<unsigned char>(line[i])) == 0) {
        if (line[i] == '#') {
          break;
        }
        tok.push_back(line[i++]);
      }
      if (!tok.empty()) {
        toks.push_back(std::move(tok));
      }
      if (i < n && line[i] == '#') {
        break;
      }
    }
  }
  return toks;
}

Result<uint64_t> ParsePositiveCount(std::string_view raw, std::string_view label) {
  const std::string_view trimmed = base::TrimAscii(raw);
  if (trimmed.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption, fmt::format("empty {}", label)));
  }
  uint64_t val = 0;
  const auto fc = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), val, 10);
  if (fc.ec != std::errc{} || fc.ptr != trimmed.data() + trimmed.size() || val == 0u) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("invalid {} '{}' (expected positive integer)", label, raw)));
  }
  return val;
}

}  // namespace

Status SimController::ExecLineCommand(std::string_view line, std::ostream& out,
                                      bool& quit_requested) {
  SVPP_ASSIGN_OR_RETURN(const std::vector<std::string> toks, SplitLineTokens(line));
  if (toks.empty()) {
    return OkStatus();
  }
  const std::string cmd = base::ToLowerAscii(toks[0]);
  if (cmd == "finish") {
    if (toks.size() > 2u) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "usage: finish [code]"));
    }
    SVPP_ASSIGN_OR_RETURN(std::string fin_out, Finish());
    out << fin_out;
    SVPP_RETURN_IF_ERROR(dumps_.CloseAll());
    quit_requested = true;
    return OkStatus();
  }
  if (cmd == "quit" || cmd == "exit" || cmd == "q") {
    if (toks.size() > 2u) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "usage: quit [code]"));
    }
    SVPP_RETURN_IF_ERROR(dumps_.CloseAll());
    quit_requested = true;
    return OkStatus();
  }
  if (cmd == "run" || cmd == "continue" || cmd == "c") {
    std::optional<uint64_t> ticks;
    bool is_abs = false;
    if (toks.size() >= 2u) {
      if (toks[1] == "-all") {
        if (toks.size() != 2u) {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidOption, "usage: run [-all | [-abs] <time>]"));
        }
      } else {
        size_t idx = 1u;
        if (toks[idx] == "-abs" || toks[idx] == "-absolute") {
          is_abs = true;
          ++idx;
        }
        if (idx >= toks.size() || toks.size() > idx + 2u) {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidOption, "usage: run [-all | [-abs] <time>]"));
        }
        std::string combined = toks[idx];
        if (idx + 1u < toks.size()) {
          combined.push_back(' ');
          combined.append(toks[idx + 1u]);
        }
        SVPP_ASSIGN_OR_RETURN(const uint64_t parsed,
                              ParseSimTimeTicks(combined, design_.timescale));
        ticks = parsed;
      }
    }
    SVPP_ASSIGN_OR_RETURN(sim::RunResult res, RunWithActions(ticks, is_abs));
    out << DrainStdoutDelta(res);
    out << fmt::format("[t={} d={}] stop={} ({})\n", res.end_time, res.stop_event.delta,
                       sim::StopReasonName(res.stop_event.reason), res.stop_event.detail);
    return OkStatus();
  }
  if (cmd == "step" || cmd == "s") {
    if (toks.size() >= 2u && base::ToLowerAscii(toks[1]) == "delta") {
      if (toks.size() > 3u) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "usage: step delta [N]"));
      }
      uint64_t n = 1u;
      if (toks.size() == 3u) {
        SVPP_ASSIGN_OR_RETURN(n, ParsePositiveCount(toks[2], "delta step count"));
      }
      SVPP_ASSIGN_OR_RETURN(sim::RunResult res, StepDelta(n));
      out << DrainStdoutDelta(res);
      return OkStatus();
    }
    if (toks.size() > 2u) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "usage: step [N | delta [N]]"));
    }
    uint64_t n = 1u;
    if (toks.size() == 2u) {
      SVPP_ASSIGN_OR_RETURN(n, ParsePositiveCount(toks[1], "step count"));
    }
    SVPP_ASSIGN_OR_RETURN(sim::RunResult res, StepTime(n));
    out << DrainStdoutDelta(res);
    return OkStatus();
  }
  if (cmd == "time" || cmd == "now") {
    if (toks.size() != 1u) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, fmt::format("usage: {}", cmd)));
    }
    out << FormatSimTimeTicks(kernel_.CurrentTime(), design_.timescale) << '\n';
    return OkStatus();
  }
  if (cmd == "scope" || cmd == "cd") {
    if (toks.size() > 2u) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "usage: scope [path | -up]"));
    }
    if (toks.size() == 1u) {
      out << (current_scope_.empty() ? "/" : current_scope_) << '\n';
      return OkStatus();
    }
    if (toks[1] == "-up" || toks[1] == "..") {
      out << ScopeUp() << '\n';
      return OkStatus();
    }
    SVPP_ASSIGN_OR_RETURN(std::string sc, SetScope(toks[1]));
    out << sc << '\n';
    return OkStatus();
  }
  if (cmd == "get" || cmd == "examine" || cmd == "print" || cmd == "value" || cmd == "p") {
    SignalRadix radix = SignalRadix::kDefault;
    std::string target;
    if (toks.size() == 2u) {
      target = toks[1];
    } else if (toks.size() == 4u && toks[1] == "-radix") {
      SVPP_ASSIGN_OR_RETURN(radix, ParseSignalRadix(toks[2]));
      target = toks[3];
    } else {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "usage: get [-radix <radix>] <signal>"));
    }
    SVPP_ASSIGN_OR_RETURN(SignalReadResult rd, GetSignal(target, radix));
    out << fmt::format("{} = {}{}\n", rd.full_path, rd.formatted, rd.is_forced ? " [FORCED]" : "");
    return OkStatus();
  }
  if (cmd == "force" || cmd == "deposit") {
    std::string_view val_tok;
    if (toks.size() == 3u) {
      val_tok = toks[2];
    } else if (toks.size() == 4u && toks[2] == "=") {
      val_tok = toks[3];
    } else {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("usage: {} <sig> [=] <val>", cmd)));
    }
    const ForceMode mode = (cmd == "force") ? ForceMode::kFreeze : ForceMode::kDeposit;
    SVPP_RETURN_IF_ERROR(ApplyForce(toks[1], val_tok, mode));
    return OkStatus();
  }
  if (cmd == "release" || cmd == "noforce") {
    if (toks.size() != 2u) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "usage: release <sig>"));
    }
    return Release(toks[1]);
  }
  if (cmd == "save" || cmd == "checkpoint") {
    if (toks.size() != 2u) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "usage: save <ckpt>"));
    }
    return SaveCheckpoint(toks[1]);
  }
  if (cmd == "restore" || cmd == "restart") {
    if (toks.size() != 2u) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "usage: restore <ckpt>"));
    }
    return RestoreCheckpoint(toks[1]);
  }
  if (cmd == "signals" || cmd == "scopes") {
    if (toks.size() > 2u) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("usage: {} [glob]", cmd)));
    }
    const std::string_view pat = toks.size() == 2u ? std::string_view(toks[1]) : "*";
    const auto items = (cmd == "signals") ? FindSignals(pat) : FindScopes(pat);
    for (const auto& item : items) {
      out << item << '\n';
    }
    return OkStatus();
  }
  if (cmd == "wave") {
    if (toks.size() != 2u) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "usage: wave <file.vcd|file.fst>"));
    }
    if (wavedb_ == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "no WaveDb attached for export"));
    }
    const std::filesystem::path p(toks[1]);
    SVPP_RETURN_IF_ERROR(ValidateIoPath(p, "wave"));
    const std::string ext = base::ToLowerAscii(p.extension().string());
    if (ext == ".fst") {
      return wavedb_->WriteFst(p);
    }
    if (ext == ".vcd") {
      return wavedb_->WriteVcd(p);
    }
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       "wave export requires a .vcd or .fst file extension"));
  }
  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown command '{}'", toks[0])));
}

Status SimController::ExecLineScript(std::string_view script, std::ostream& out) {
  std::string current;
  bool quit_req = false;
  auto flush = [&]() -> Status {
    const std::string_view trimmed = base::TrimAscii(current);
    if (!trimmed.empty()) {
      SVPP_RETURN_IF_ERROR(ExecLineCommand(trimmed, out, quit_req));
    }
    current.clear();
    return OkStatus();
  };
  bool in_quote = false;
  bool in_comment = false;
  for (size_t i = 0; i < script.size(); ++i) {
    const char ch = script[i];
    if (in_comment) {
      if (ch == '\n') {
        in_comment = false;
        SVPP_RETURN_IF_ERROR(flush());
        if (quit_req) {
          return OkStatus();
        }
      }
      continue;
    }
    if (in_quote) {
      if (ch == '\\' && i + 1u < script.size() &&
          (script[i + 1u] == '"' || script[i + 1u] == '\\')) {
        current.push_back(ch);
        current.push_back(script[++i]);
        continue;
      }
      current.push_back(ch);
      if (ch == '"') {
        in_quote = false;
      }
      continue;
    }
    if (ch == '"') {
      in_quote = true;
      current.push_back(ch);
      continue;
    }
    if (ch == '#') {
      in_comment = true;
      continue;
    }
    if (ch == '\n' || ch == ';') {
      SVPP_RETURN_IF_ERROR(flush());
      if (quit_req) {
        return OkStatus();
      }
      continue;
    }
    current.push_back(ch);
  }
  if (in_quote) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "unterminated double-quoted string"));
  }
  return flush();
}

}  // namespace svpp::control
