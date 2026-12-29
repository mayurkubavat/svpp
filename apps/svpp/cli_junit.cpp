/// @file cli_junit.cpp
/// @brief Run verdict classification, unified CLI exit codes, stderr verdict summaries, and
///        native JUnit XML report export (`apps/svpp`).

#include <fmt/format.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "cli_log.hpp"

namespace svpp::cli {

namespace {

// Return the byte count for a non-ASCII UTF-8 scalar, or zero on malformed input.
size_t Utf8ScalarWidth(std::string_view s) {
  const auto lead = static_cast<unsigned char>(s.front());
  if (lead < 0xc2u || lead > 0xf4u) {
    return 0;
  }
  const size_t width = lead < 0xe0u ? 2u : (lead < 0xf0u ? 3u : 4u);
  if (s.size() < width) {
    return 0;
  }
  for (size_t i = 1; i < width; ++i) {
    if ((static_cast<unsigned char>(s[i]) & 0xc0u) != 0x80u) {
      return 0;
    }
  }
  // Exclude overlong encodings, surrogate code points and values above U+10FFFF.
  const auto second = static_cast<unsigned char>(s[1]);
  if ((lead == 0xe0u && second < 0xa0u) || (lead == 0xedu && second >= 0xa0u) ||
      (lead == 0xf0u && second < 0x90u) || (lead == 0xf4u && second >= 0x90u)) {
    return 0;
  }
  return width;
}

std::string EscapeXml(std::string_view s, bool attribute) {
  std::string out;
  out.reserve(s.size() + 16u);
  while (!s.empty()) {
    const char ch = s.front();
    if (static_cast<unsigned char>(ch) >= 0x80u) {
      const size_t width = Utf8ScalarWidth(s);
      const auto scalar = s.substr(0, width);
      // XML 1.0 also excludes the otherwise valid UTF-8 scalars U+FFFE and U+FFFF.
      if (width == 0 || scalar == "\xef\xbf\xbe" || scalar == "\xef\xbf\xbf") {
        out += "\xef\xbf\xbd";
      } else {
        out += scalar;
      }
      s.remove_prefix(width == 0 ? 1u : width);
      continue;
    }
    s.remove_prefix(1);
    switch (ch) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += attribute ? "&quot;" : "\"";
        break;
      case '\'':
        out += attribute ? "&apos;" : "'";
        break;
      default:
        if (static_cast<unsigned char>(ch) >= 0x20u || ch == '\n' || ch == '\r' || ch == '\t') {
          out.push_back(ch);
        }
        break;
    }
  }
  return out;
}

std::string EscapeXmlAttr(std::string_view s) {
  return EscapeXml(s, true);
}

std::string EscapeXmlText(std::string_view s) {
  return EscapeXml(s, false);
}

}  // namespace

const char* VerdictName(RunVerdict verdict) {
  switch (verdict) {
    case RunVerdict::kPass:
      return "pass";
    case RunVerdict::kFail:
      return "fail";
    case RunVerdict::kIncomplete:
      return "incomplete";
  }
  return "incomplete";
}

int ExitCodeForRun(const RunOutcome& outcome, bool strict_time_limit_hit) noexcept {
  if (strict_time_limit_hit) {
    return static_cast<int>(svpp::ExitCode::kTimeLimit);
  }
  if (outcome.verdict == RunVerdict::kFail) {
    return static_cast<int>(svpp::ExitCode::kRuntime);
  }
  return static_cast<int>(svpp::ExitCode::kOk);
}

void EmitRunVerdictStderr(const svpp::sim::RunResult& res, const RunOutcome& outcome,
                          bool has_save_ckpt, bool quiet_mode) {
  if (quiet_mode) {
    return;
  }
  if (res.assertions_failed_unhandled > 0u || (res.hit_time_limit && !has_save_ckpt)) {
    CliPrintStderr(fmt::format("sv++: {}: {}\n", VerdictName(outcome.verdict), outcome.detail));
  }
}

RunOutcome ClassifyRun(const svpp::ir::SimDesign& design, const svpp::sim::RunResult& res,
                       std::optional<bool> uvm_report_errors_override) {
  RunOutcome out{
      .verdict = RunVerdict::kFail,
      .uvm_report_errors = uvm_report_errors_override.value_or(HasUvmReportErrors(res.stdout_text)),
  };
  // An observed failure remains actionable even if the run later times out.
  if (res.assertions_failed_unhandled > 0u) {
    out.detail = fmt::format("{} assertion(s) failed", res.assertions_failed_unhandled);
    for (const auto& event : res.assertion_events) {
      if (event.outcome == svpp::sim::AssertionOutcome::kFail && !event.has_fail_action &&
          (!out.first_failure || event.time < out.first_failure->time)) {
        out.first_failure = event;
      }
    }
    if (out.first_failure) {
      const auto& event = *out.first_failure;
      const auto& loc = event.loc;
      const uint32_t file = loc.HasExpansion() ? loc.expansion_file : loc.file;
      const uint32_t line = loc.HasExpansion() ? loc.expansion_line : loc.line;
      std::string prefix;
      if (file > 0u && file <= design.files.size() && line > 0u) {
        out.failure_file = design.files[file - 1u].path;
        out.failure_line = line;
        prefix = fmt::format("{}:{}: ", out.failure_file, line);
      }
      out.detail = fmt::format("{}assertion failed at t={} [{}] {}", prefix, event.time,
                               event.label, event.message);
    }
  } else if (res.fatal_count > 0u) {
    out.detail = fmt::format("{} $fatal invocation(s)", res.fatal_count);
  } else if (res.error_count > 0u) {
    out.detail = fmt::format("{} $error invocation(s)", res.error_count);
  } else if (out.uvm_report_errors) {
    out.detail = "UVM_ERROR / UVM_FATAL reported in simulation log";
  } else if (res.stop_event.reason == svpp::sim::StopReason::kStopped) {
    out.verdict = RunVerdict::kIncomplete;
    out.detail = "stopped by $stop";
  } else if (res.hit_time_limit || res.stopped_externally ||
             (res.stop_event.reason != svpp::sim::StopReason::kFinished &&
              res.stop_event.reason != svpp::sim::StopReason::kEventExhausted)) {
    out.verdict = RunVerdict::kIncomplete;
    out.detail = res.stop_event.detail;
  } else {
    out.verdict = RunVerdict::kPass;
  }
  return out;
}

svpp::Status WriteJunitReport(const std::filesystem::path& out_path, std::string_view suite_name,
                              const std::vector<JunitTestCase>& cases) {
  std::error_code ec;
  if (const auto parent = out_path.parent_path(); !parent.empty()) {
    std::filesystem::create_directories(parent, ec);
  }
  std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("cannot open JUnit XML output '{}'", out_path.string())));
  }

  size_t failures = 0;
  size_t skipped = 0;
  uint64_t total_us = 0;
  for (const auto& tc : cases) {
    if (tc.verdict == RunVerdict::kFail) {
      ++failures;
    } else if (tc.verdict == RunVerdict::kIncomplete) {
      ++skipped;
    }
    total_us += tc.wall_us;
  }
  const double total_sec = static_cast<double>(total_us) / 1e6;

  ofs << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
  ofs << fmt::format("<testsuites tests=\"{}\" failures=\"{}\" skipped=\"{}\" time=\"{:.6f}\">\n",
                     cases.size(), failures, skipped, total_sec);
  ofs << fmt::format(
      "  <testsuite name=\"{}\" tests=\"{}\" failures=\"{}\" skipped=\"{}\" time=\"{:.6f}\">\n",
      EscapeXmlAttr(suite_name), cases.size(), failures, skipped, total_sec);
  for (const auto& tc : cases) {
    const double sec = static_cast<double>(tc.wall_us) / 1e6;
    const std::string cls = tc.classname.empty() ? std::string(suite_name) : tc.classname;
    ofs << fmt::format(R"(    <testcase classname="{}" name="{}" time="{:.6f}")",
                       EscapeXmlAttr(cls), EscapeXmlAttr(tc.name), sec);
    if (tc.verdict == RunVerdict::kPass && tc.stdout_text.empty()) {
      ofs << "/>\n";
      continue;
    }
    ofs << ">\n";
    if (tc.verdict == RunVerdict::kFail) {
      ofs << fmt::format("      <failure message=\"{}\">{}</failure>\n",
                         EscapeXmlAttr(tc.failure_message), EscapeXmlText(tc.failure_message));
    } else if (tc.verdict == RunVerdict::kIncomplete) {
      ofs << fmt::format("      <skipped message=\"{}\"/>\n", EscapeXmlAttr(tc.failure_message));
    }
    if (!tc.stdout_text.empty()) {
      ofs << "      <system-out>" << EscapeXmlText(tc.stdout_text) << "</system-out>\n";
    }
    ofs << "    </testcase>\n";
  }
  ofs << "  </testsuite>\n";
  ofs << "</testsuites>\n";
  ofs.flush();
  if (!ofs.good()) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kIo,
                          fmt::format("failed writing JUnit XML output '{}'", out_path.string())));
  }
  return svpp::OkStatus();
}

}  // namespace svpp::cli
