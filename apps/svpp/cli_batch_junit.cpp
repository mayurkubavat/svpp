// =============================================================================
// apps/svpp/cli_batch_junit.cpp — Native JUnit XML Export & In-Process Batch Runner
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// 1. `WriteJunitReport`: Serializes one or more test case outcomes (name, pass/fail,
//    elapsed wall-clock seconds, stdout, failure summary) into a standard JUnit XML
//    `<testsuites><testsuite>...` file for CI / Bazel / pytest consumption.
// 2. `HandleBatchSubcommand` (`sv++ batch`):
//    - Mode A (Snapshot reuse): `sv++ batch [opts] <design.sv>... --run <name>[:+ARG1,+ARG2] ...`
//      Compiles & elaborates the design ONCE, captures a `t=0` `KernelSnapshot`, and
//      executes each `--run` case in-process after `RestoreSnapshot` (zero process-spawn
//      or re-elaboration overhead).
//    - Mode B (Multi-suite in-process): `sv++ batch [opts] --suite <name>=<file.sv> ...`
//      Compiles and runs multiple independent SV/SVUnit suites inside a single `sv++`
//      process, reporting aggregated pass/fail + wall time as human text, `--json`,
//      and/or `--junit <results.xml>`.
// =============================================================================

#include <fmt/format.h>
#include <yyjson.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"

namespace svpp::cli {

namespace {

std::string EscapeXmlAttr(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 16u);
  for (const char ch : s) {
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
        out += "&quot;";
        break;
      case '\'':
        out += "&apos;";
        break;
      default:
        out.push_back(ch);
        break;
    }
  }
  return out;
}

std::string EscapeXmlText(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 16u);
  for (const char ch : s) {
    if (ch == '&') {
      out += "&amp;";
    } else if (ch == '<') {
      out += "&lt;";
    } else if (ch == '>') {
      out += "&gt;";
    } else if (static_cast<unsigned char>(ch) >= 0x20u || ch == '\n' || ch == '\r' || ch == '\t') {
      out.push_back(ch);
    }
  }
  return out;
}

std::vector<std::string> SplitCsv(std::string_view s) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= s.size()) {
    const size_t comma = s.find(',', pos);
    const std::string_view tok =
        (comma == std::string_view::npos) ? s.substr(pos) : s.substr(pos, comma - pos);
    if (!tok.empty()) {
      const std::string_view clean = (tok.front() == '+') ? tok.substr(1u) : tok;
      if (!clean.empty()) {
        out.emplace_back(clean);
      }
    }
    if (comma == std::string_view::npos) {
      break;
    }
    pos = comma + 1u;
  }
  return out;
}

bool HasRunFailure(const svpp::sim::RunResult& res, std::string& reason_out) {
  if (res.assertions_failed > 0u) {
    reason_out = fmt::format("{} SVA assertion(s) failed", res.assertions_failed);
    return true;
  }
  if (res.fatal_count > 0u) {
    reason_out = fmt::format("{} $fatal invocation(s)", res.fatal_count);
    return true;
  }
  if (res.error_count > 0u) {
    reason_out = fmt::format("{} $error invocation(s)", res.error_count);
    return true;
  }
  if (HasUvmReportErrors(res.stdout_text)) {
    reason_out = "UVM_ERROR / UVM_FATAL reported in simulation log";
    return true;
  }
  return false;
}

std::string FormatBatchJson(const std::vector<JunitTestCase>& cases, uint64_t total_wall_us) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  uint64_t passed = 0;
  uint64_t failed = 0;
  for (const auto& tc : cases) {
    if (tc.passed) {
      ++passed;
    } else {
      ++failed;
    }
  }
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.batch/1");
  yyjson_mut_obj_add_uint(doc, root, "total", cases.size());
  yyjson_mut_obj_add_uint(doc, root, "passed", passed);
  yyjson_mut_obj_add_uint(doc, root, "failed", failed);
  yyjson_mut_obj_add_uint(doc, root, "wall_us", total_wall_us);

  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const auto& tc : cases) {
    yyjson_mut_val* item = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, item, "name", tc.name.data(), tc.name.size());
    yyjson_mut_obj_add_bool(doc, item, "passed", tc.passed);
    yyjson_mut_obj_add_uint(doc, item, "wall_us", tc.wall_us);
    if (!tc.failure_message.empty()) {
      yyjson_mut_obj_add_strncpy(doc, item, "failure", tc.failure_message.data(),
                                 tc.failure_message.size());
    }
    yyjson_mut_arr_append(arr, item);
  }
  yyjson_mut_obj_add_val(doc, root, "cases", arr);
  return WriteMut(doc);
}

}  // namespace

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
  uint64_t total_us = 0;
  for (const auto& tc : cases) {
    if (!tc.passed) {
      ++failures;
    }
    total_us += tc.wall_us;
  }
  const double total_sec = static_cast<double>(total_us) / 1e6;

  ofs << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
  ofs << fmt::format("<testsuites tests=\"{}\" failures=\"{}\" time=\"{:.6f}\">\n", cases.size(),
                     failures, total_sec);
  ofs << fmt::format("  <testsuite name=\"{}\" tests=\"{}\" failures=\"{}\" time=\"{:.6f}\">\n",
                     EscapeXmlAttr(suite_name), cases.size(), failures, total_sec);
  for (const auto& tc : cases) {
    const double sec = static_cast<double>(tc.wall_us) / 1e6;
    const std::string cls = tc.classname.empty() ? std::string(suite_name) : tc.classname;
    ofs << fmt::format("    <testcase classname=\"{}\" name=\"{}\" time=\"{:.6f}\"",
                       EscapeXmlAttr(cls), EscapeXmlAttr(tc.name), sec);
    if (tc.passed && tc.stdout_text.empty()) {
      ofs << "/>\n";
      continue;
    }
    ofs << ">\n";
    if (!tc.passed) {
      ofs << fmt::format("      <failure message=\"{}\">{}</failure>\n",
                         EscapeXmlAttr(tc.failure_message), EscapeXmlText(tc.failure_message));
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

int HandleBatchSubcommand(int argc, char** argv) {
  ParsedInputs in;
  svpp::sim::RunOptions run_opts;
  bool json_mode = false;
  std::optional<std::filesystem::path> junit_path;
  struct SuiteSpec {
    std::string name;
    std::filesystem::path file;
  };
  struct RunSpec {
    std::string name;
    std::vector<std::string> plusargs;
  };
  std::vector<SuiteSpec> suites;
  std::vector<RunSpec> runs;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "-h" || arg == "--help") {
      fmt::print(
          "Usage:\n"
          "  sv++ batch [options] <file.sv>... --run <name>[:+ARG1,+ARG2] [--junit <xml>] "
          "[--json]\n"
          "  sv++ batch [options] --suite <name>=<file.sv> [--suite ...] [--junit <xml>] "
          "[--json]\n");
      return 0;
    }
    if (arg == "--json") {
      json_mode = true;
      continue;
    }
    if (arg == "--junit" && i + 1 < argc) {
      junit_path = argv[++i];
      continue;
    }
    if (arg == "--suite" && i + 1 < argc) {
      const std::string_view spec(argv[++i]);
      const size_t eq = spec.find('=');
      if (eq != std::string_view::npos) {
        suites.push_back(SuiteSpec{.name = std::string(spec.substr(0, eq)),
                                   .file = std::filesystem::path(spec.substr(eq + 1u))});
      } else {
        std::filesystem::path p(spec);
        suites.push_back(SuiteSpec{.name = p.stem().string(), .file = std::move(p)});
      }
      continue;
    }
    if (arg == "--run" && i + 1 < argc) {
      const std::string_view spec(argv[++i]);
      const size_t colon = spec.find(':');
      if (colon == std::string_view::npos) {
        runs.push_back(RunSpec{.name = std::string(spec), .plusargs = {}});
      } else {
        runs.push_back(RunSpec{.name = std::string(spec.substr(0, colon)),
                               .plusargs = SplitCsv(spec.substr(colon + 1u))});
      }
      continue;
    }
    svpp::Status st = svpp::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, run_opts.max_time, st)) {
      if (!st.has_value()) {
        PrintCliError(st.error(), in.diag_opts, json_mode);
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'sv++ batch'\n", arg);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    in.files.emplace_back(arg);
  }

  if (suites.empty() && (in.files.empty() || runs.empty())) {
    fmt::print(stderr,
               "usage: sv++ batch [options] (<file.sv>... --run <name>[:+ARGS]... | --suite "
               "<name>=<file.sv>...)\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }

  const auto t_start = std::chrono::steady_clock::now();
  std::vector<JunitTestCase> results;
  bool any_fail = false;

  if (!suites.empty()) {
    for (const auto& s : suites) {
      const auto ct0 = std::chrono::steady_clock::now();
      std::vector<std::filesystem::path> files = in.files;
      files.push_back(s.file);
      auto design = svpp::frontend::CompileFiles(files, in.comp_opts);
      if (!design.has_value()) {
        any_fail = true;
        const auto dt = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - ct0)
                            .count();
        results.push_back(JunitTestCase{
            .classname = "svpp.batch",
            .name = s.name,
            .passed = false,
            .wall_us = static_cast<uint64_t>(dt),
            .failure_message = design.error().Format(),
            .stdout_text = {},
        });
        continue;
      }
      if (in.timescale_override.has_value()) {
        design->timescale = *in.timescale_override;
      }
      svpp::sim::RunOptions opts = run_opts;
      opts.plusargs = in.plusargs;
      svpp::sim::Kernel kernel(*design, opts);
      auto res = kernel.Run();
      const auto dt = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::steady_clock::now() - ct0)
                          .count();
      if (!res.has_value()) {
        any_fail = true;
        results.push_back(JunitTestCase{
            .classname = "svpp.batch",
            .name = s.name,
            .passed = false,
            .wall_us = static_cast<uint64_t>(dt),
            .failure_message = res.error().Format(),
            .stdout_text = {},
        });
      } else {
        std::string fail_msg;
        const bool failed = HasRunFailure(*res, fail_msg);
        if (failed) {
          any_fail = true;
        }
        results.push_back(JunitTestCase{
            .classname = "svpp.batch",
            .name = s.name,
            .passed = !failed,
            .wall_us = static_cast<uint64_t>(dt),
            .failure_message = std::move(fail_msg),
            .stdout_text = std::move(res->stdout_text),
        });
      }
    }
  } else {
    // Elaborate once, instantiate a fresh `Kernel` per `--run` case (zero re-parse/re-elab).
    auto design = svpp::frontend::CompileFiles(in.files, in.comp_opts);
    if (!design.has_value()) {
      PrintCliError(design.error(), in.diag_opts, json_mode);
      return static_cast<int>(design.error().CliExitCode());
    }
    if (in.timescale_override.has_value()) {
      design->timescale = *in.timescale_override;
    }

    for (const auto& r : runs) {
      const auto ct0 = std::chrono::steady_clock::now();
      svpp::sim::RunOptions opts = run_opts;
      opts.plusargs = in.plusargs;
      opts.plusargs.insert(opts.plusargs.end(), r.plusargs.begin(), r.plusargs.end());
      svpp::sim::Kernel kernel(*design, opts);
      auto res = kernel.Run();
      const auto dt = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::steady_clock::now() - ct0)
                          .count();
      if (!res.has_value()) {
        any_fail = true;
        results.push_back(JunitTestCase{
            .classname = "svpp.batch",
            .name = r.name,
            .passed = false,
            .wall_us = static_cast<uint64_t>(dt),
            .failure_message = res.error().Format(),
            .stdout_text = {},
        });
      } else {
        std::string fail_msg;
        const bool failed = HasRunFailure(*res, fail_msg);
        if (failed) {
          any_fail = true;
        }
        results.push_back(JunitTestCase{
            .classname = "svpp.batch",
            .name = r.name,
            .passed = !failed,
            .wall_us = static_cast<uint64_t>(dt),
            .failure_message = std::move(fail_msg),
            .stdout_text = std::move(res->stdout_text),
        });
      }
    }
  }

  const auto total_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                  std::chrono::steady_clock::now() - t_start)
                                                  .count());

  if (junit_path.has_value()) {
    if (auto st = WriteJunitReport(*junit_path, "svpp.batch", results); !st.has_value()) {
      PrintCliError(st.error(), in.diag_opts, json_mode);
      return static_cast<int>(st.error().CliExitCode());
    }
  }

  if (json_mode) {
    fmt::print("{}\n", FormatBatchJson(results, total_us));
  } else {
    size_t pass_cnt = 0;
    for (const auto& tc : results) {
      if (tc.passed) {
        ++pass_cnt;
      }
      fmt::print("[{}] {:<32} ({:.2f} ms){}\n", tc.passed ? "PASS" : "FAIL", tc.name,
                 static_cast<double>(tc.wall_us) / 1000.0,
                 tc.passed ? "" : fmt::format(" — {}", tc.failure_message));
    }
    fmt::print("sv++ batch: {}/{} passed ({:.2f} ms total)\n", pass_cnt, results.size(),
               static_cast<double>(total_us) / 1000.0);
  }
  return any_fail ? static_cast<int>(svpp::ExitCode::kRuntime)
                  : static_cast<int>(svpp::ExitCode::kOk);
}

}  // namespace svpp::cli
