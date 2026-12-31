/// @file cli_batch_junit.cpp
/// @brief In-process `sv++ batch` runner supporting multi-run and multi-suite regressions
///        (`apps/svpp`).
///
/// Supports:
///   - Mode A (multi-run): elaborates once and runs each `--run <name>[:+ARGS]` case in-process.
///   - Mode B (multi-suite): compiles and runs multiple `--suite <name>=<file.sv>` suites in one
///     process, propagating `-C`, `--upf`, `-sv_lib`, `--vpi`, `-uvm`, `--seed`, and `--max-*`
///     runtime limits.

#include <fmt/format.h>
#include <yyjson.h>

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_compat.hpp"
#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "cli_log.hpp"

namespace svpp::cli {

namespace {

struct ParsedRunSpec {
  std::string name;
  std::vector<std::string> plusargs;
  std::optional<uint32_t> seed;
};

// Splits `--run` plusarg specifications without shredding commas inside UVM values such as
// `+uvm_set_config_int=uvm_test_top.env,cnt,4`.
svpp::Result<ParsedRunSpec> ParseRunSpec(std::string_view spec) {
  ParsedRunSpec out;
  const size_t colon = spec.find(':');
  if (colon == std::string_view::npos) {
    out.name = std::string(spec);
    return out;
  }
  out.name = std::string(spec.substr(0, colon));
  const std::string_view rest = spec.substr(colon + 1u);
  if (rest.empty()) {
    return out;
  }

  std::vector<std::string_view> raw_tokens;
  if (rest.find(';') != std::string_view::npos) {
    size_t pos = 0;
    while (pos <= rest.size()) {
      const size_t semi = rest.find(';', pos);
      const std::string_view tok =
          (semi == std::string_view::npos) ? rest.substr(pos) : rest.substr(pos, semi - pos);
      if (!tok.empty()) {
        raw_tokens.push_back(tok);
      }
      if (semi == std::string_view::npos) {
        break;
      }
      pos = semi + 1u;
    }
  } else if (rest.front() == '+' || rest.find(",+") != std::string_view::npos) {
    size_t start = 0;
    for (size_t i = 0; i < rest.size(); ++i) {
      if (rest[i] == ',' && i + 1u < rest.size()) {
        const std::string_view after = rest.substr(i + 1u);
        if (after.front() == '+' || after.starts_with("seed=")) {
          if (i > start) {
            raw_tokens.push_back(rest.substr(start, i - start));
          }
          start = i + 1u;
        }
      }
    }
    if (start < rest.size()) {
      raw_tokens.push_back(rest.substr(start));
    }
  } else {
    size_t pos = 0;
    while (pos <= rest.size()) {
      const size_t comma = rest.find(',', pos);
      const std::string_view tok =
          (comma == std::string_view::npos) ? rest.substr(pos) : rest.substr(pos, comma - pos);
      if (!tok.empty()) {
        raw_tokens.push_back(tok);
      }
      if (comma == std::string_view::npos) {
        break;
      }
      pos = comma + 1u;
    }
  }

  for (const std::string_view raw : raw_tokens) {
    const bool had_plus = (!raw.empty() && raw.front() == '+');
    const std::string_view clean = had_plus ? raw.substr(1u) : raw;
    if (clean.empty()) {
      continue;
    }
    if (!had_plus && clean.starts_with("seed=")) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t s, ParseSeedToken("seed", clean.substr(5u)));
      out.seed = s;
      continue;
    }
    if (clean.starts_with("ntb_random_seed=")) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t s,
                            ParseSeedToken("+ntb_random_seed", clean.substr(16u)));
      out.seed = s;
      out.plusargs.push_back(fmt::format("ntb_random_seed={}", s));
      continue;
    }
    if (clean == "ntb_random_seed_automatic") {
      const uint32_t s = DrawRandomSeed32();
      out.seed = s;
      out.plusargs.emplace_back("ntb_random_seed_automatic");
      out.plusargs.push_back(fmt::format("ntb_random_seed={}", s));
      continue;
    }
    out.plusargs.emplace_back(clean);
  }
  return out;
}

std::string FormatBatchJson(const std::vector<JunitTestCase>& cases, uint64_t total_wall_us) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  uint64_t passed = 0;
  uint64_t failed = 0;
  for (const auto& tc : cases) {
    if (tc.verdict == RunVerdict::kPass) {
      ++passed;
    } else if (tc.verdict == RunVerdict::kFail) {
      ++failed;
    }
  }
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.batch/1");
  yyjson_mut_obj_add_uint(doc, root, "total", cases.size());
  yyjson_mut_obj_add_uint(doc, root, "passed", passed);
  yyjson_mut_obj_add_uint(doc, root, "failed", failed);
  yyjson_mut_obj_add_uint(doc, root, "incomplete", cases.size() - passed - failed);
  yyjson_mut_obj_add_uint(doc, root, "wall_us", total_wall_us);

  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const auto& tc : cases) {
    yyjson_mut_val* item = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, item, "name", tc.name.data(), tc.name.size());
    yyjson_mut_obj_add_bool(doc, item, "passed", tc.verdict == RunVerdict::kPass);
    yyjson_mut_obj_add_str(doc, item, "verdict", VerdictName(tc.verdict));
    yyjson_mut_obj_add_uint(doc, item, "wall_us", tc.wall_us);
    if (!tc.failure_message.empty()) {
      const char* key = tc.verdict == RunVerdict::kFail ? "failure" : "reason";
      yyjson_mut_obj_add_strncpy(doc, item, key, tc.failure_message.data(),
                                 tc.failure_message.size());
    }
    yyjson_mut_arr_append(arr, item);
  }
  yyjson_mut_obj_add_val(doc, root, "cases", arr);
  return WriteMut(doc);
}

}  // namespace

int HandleBatchSubcommand(int argc, char** argv) {
  ParsedInputs in;
  svpp::sim::RunOptions run_opts;
  CovUvmCliOptions cov_uvm_opts;
  bool json_mode = false;
  bool stats_json_unused = false;
  bool strict_time_limit = false;
  bool sim_only = false;
  bool end_of_options = false;
  std::string solver_name = "z3";
  std::optional<std::filesystem::path> junit_path;
  std::optional<std::filesystem::path> fst_path;
  struct SuiteSpec {
    std::string name;
    std::filesystem::path file;
  };
  std::vector<SuiteSpec> suites;
  std::vector<ParsedRunSpec> runs;

  PreScanOutputFlags(argc, argv, 2, json_mode, stats_json_unused, in.diag_opts);

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (!end_of_options) {
      if (arg == "--") {
        end_of_options = true;
        continue;
      }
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
      if (arg == "--strict-time-limit") {
        strict_time_limit = true;
        continue;
      }
      if (arg == "--sim-only") {
        sim_only = true;
        continue;
      }
      std::string_view val;
      svpp::Status opt_err = svpp::OkStatus();
      if (MatchCliFlagValue(argc, argv, i, {"--junit"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        junit_path = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--solver"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        solver_name = std::string(val);
        if (solver_name != "z3" && solver_name != "cudd" && solver_name != "Z3" &&
            solver_name != "CUDD") {
          const auto err = svpp::Error::Make(
              svpp::ErrorCode::kInvalidOption,
              fmt::format("unknown solver '{}' (expected z3 or cudd)", solver_name));
          PrintCliError(err, in.diag_opts, json_mode);
          return static_cast<int>(err.CliExitCode());
        }
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--backend"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        if (val == "scalar") {
          run_opts.backend = svpp::sim::BackendKind::kCpuScalar;
        } else if (val == "parallel") {
          run_opts.backend = svpp::sim::BackendKind::kCpuParallel;
        } else {
          const auto err = svpp::Error::Make(
              svpp::ErrorCode::kInvalidOption,
              fmt::format("unknown backend '{}' (expected scalar or parallel)", val));
          PrintCliError(err, in.diag_opts, json_mode);
          return static_cast<int>(err.CliExitCode());
        }
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--threads"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        auto parsed = ParseCliU32("--threads", val);
        if (!parsed.has_value()) {
          PrintCliError(parsed.error(), in.diag_opts, json_mode);
          return static_cast<int>(parsed.error().CliExitCode());
        }
        run_opts.threads = *parsed;
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--vcd"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        run_opts.vcd_path = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--fst"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        fst_path = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--suite"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        const size_t eq = val.find('=');
        if (eq != std::string_view::npos) {
          suites.push_back(SuiteSpec{.name = std::string(val.substr(0, eq)),
                                     .file = ResolveCliPath(in.cli_cwd, val.substr(eq + 1u))});
        } else {
          std::filesystem::path p = ResolveCliPath(in.cli_cwd, val);
          suites.push_back(SuiteSpec{.name = p.stem().string(), .file = std::move(p)});
        }
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--run"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        auto parsed = ParseRunSpec(val);
        if (!parsed.has_value()) {
          PrintCliError(parsed.error(), in.diag_opts, json_mode);
          return static_cast<int>(parsed.error().CliExitCode());
        }
        runs.push_back(std::move(*parsed));
        continue;
      }
      svpp::Status cov_st = svpp::OkStatus();
      if (TryConsumeCovUvmOption(argc, argv, i, cov_uvm_opts, cov_st)) {
        if (!cov_st.has_value()) {
          PrintCliError(cov_st.error(), in.diag_opts, json_mode);
          return static_cast<int>(cov_st.error().CliExitCode());
        }
        continue;
      }
      svpp::Status st = svpp::OkStatus();
      if (TryConsumeCommonOption(argc, argv, i, in, run_opts.max_time, st,
                                 CompatOptionPolicy{.allow_quiet = true})) {
        if (!st.has_value()) {
          PrintCliError(st.error(), in.diag_opts, json_mode);
          return static_cast<int>(st.error().CliExitCode());
        }
        continue;
      }
      if (!arg.empty() && arg[0] == '-') {
        const auto err =
            svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                              fmt::format("unknown option '{}' for 'sv++ batch'", arg));
        PrintCliError(err, in.diag_opts, json_mode);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
    }
    if (auto cst = CheckPositionalNotCSource(arg); !cst.has_value()) {
      PrintCliError(cst.error(), in.diag_opts, json_mode);
      return static_cast<int>(cst.error().CliExitCode());
    }
    in.files.push_back(ResolveCliPath(in.cli_cwd, arg));
  }

  CliLogTee log_tee;
  if (in.log_path.has_value()) {
    if (auto lst = log_tee.Open(ResolveCliPath(in.cli_cwd, in.log_path->string()));
        !lst.has_value()) {
      PrintCliError(lst.error(), in.diag_opts, json_mode);
      return static_cast<int>(lst.error().CliExitCode());
    }
  }

  if (suites.empty() && (in.files.empty() || runs.empty())) {
    CliPrintStderr(
        "usage: sv++ batch [options] (<file.sv>... --run <name>[:+ARGS]... | --suite "
        "<name>=<file.sv>...)\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  SyncParsedInputsToCovUvm(in, cov_uvm_opts);
  const size_t total_cases = suites.empty() ? runs.size() : suites.size();
  if (total_cases > 1u &&
      (cov_uvm_opts.code_cov_json_path.has_value() || cov_uvm_opts.ucis_path.has_value())) {
    const auto err = svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        "--code-cov-json and --ucis cannot write multiple batch cases to one output path");
    PrintCliError(err, in.diag_opts, json_mode);
    return static_cast<int>(err.CliExitCode());
  }

  if (!sim_only) {
#ifdef SVPP_HAS_CRAVE
    in.comp_opts.features.enable_crv = true;
#endif
#ifdef SVPP_HAS_FC4SC
    in.comp_opts.features.enable_coverage = true;
#endif
  }

  if (junit_path.has_value()) {
    junit_path = ResolveCliPath(in.cli_cwd, junit_path->string());
  }
  if (run_opts.vcd_path.has_value()) {
    run_opts.vcd_path = ResolveCliPath(in.cli_cwd, run_opts.vcd_path->string());
  }
  if (fst_path.has_value()) {
    fst_path = ResolveCliPath(in.cli_cwd, fst_path->string());
  }

  const uint32_t base_seed = in.seed.value_or(1u);
  ScopedSignalStopGuard sig_guard;
  const auto t_start = std::chrono::steady_clock::now();
  std::vector<JunitTestCase> results;
  bool any_fail = false;
  bool any_strict_incomplete = false;
  bool any_unexpected_incomplete = false;

  auto push_fail = [&](const std::string& case_name, std::string msg,
                       std::chrono::steady_clock::time_point ct0) {
    any_fail = true;
    const auto dt = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - ct0)
                        .count();
    results.push_back(JunitTestCase{
        .classname = "svpp.batch",
        .name = case_name,
        .verdict = RunVerdict::kFail,
        .wall_us = static_cast<uint64_t>(dt),
        .failure_message = std::move(msg),
        .stdout_text = {},
    });
  };

  auto run_single_case = [&](svpp::ir::SimDesign& design, const std::string& case_name,
                             const std::vector<std::string>& extra_plusargs,
                             std::optional<uint32_t> case_seed_override,
                             std::chrono::steady_clock::time_point ct0) {
    const uint32_t case_seed = case_seed_override.value_or(base_seed);
    svpp::sim::RunOptions opts = run_opts;
    ApplyRuntimeLimits(in.limits, opts);
    opts.xprop = in.xprop;
    opts.initreg = in.initreg;
    opts.prng_seed = case_seed;
    opts.stop_flag = sig_guard.StopFlag();
    if (in.cli_cwd.has_value()) {
      opts.work_dir = *in.cli_cwd;
    }
    // Prepend per-run plusargs ahead of base plusargs so `$value$plusargs` first-match honors
    // per-run overrides.
    opts.plusargs.insert(opts.plusargs.end(), extra_plusargs.begin(), extra_plusargs.end());
    opts.plusargs.insert(opts.plusargs.end(), in.plusargs.begin(), in.plusargs.end());

    CliSimSession sess;
    CliSimBootstrapOptions bopts;
    bopts.sim_only = sim_only;
    bopts.crv_seed = case_seed;
    bopts.solver_name = solver_name;
    bopts.enable_code_cov = cov_uvm_opts.NeedsCodeCoverage();
    bopts.fst_path = fst_path;
    bopts.attach_fst_recorder = fst_path.has_value();
    if (auto bst = BootstrapCliSimSession(design, in, opts, bopts, sess); !bst.has_value()) {
      push_fail(case_name, bst.error().Format(), ct0);
      return;
    }

    std::string vpi_log;
    auto res = RunWithOptionalVpi(design, *sess.kernel, in, argc, argv, vpi_log);
    sess.kernel->SetPhaseHook(nullptr);
    if (fst_path.has_value()) {
      if (auto fst_st = sess.fst_writer.Close(); !fst_st.has_value()) {
        push_fail(case_name, fst_st.error().Format(), ct0);
        return;
      }
    }
    if (!res.has_value()) {
      push_fail(case_name, res.error().Format(), ct0);
      return;
    }
    if (cov_uvm_opts.NeedsCodeCoverage()) {
      if (auto cst = EmitCodeCovAndUcisOutputs(cov_uvm_opts, sess.code_cov.get(),
                                               sess.cov_collector.get(), *sess.kernel, json_mode);
          !cst.has_value()) {
        push_fail(case_name, cst.error().Format(), ct0);
        return;
      }
    }
    const auto dt = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - ct0)
                        .count();
    auto outcome = ClassifyRun(design, *res);
    const int case_rc = ExitCodeForRun(outcome, strict_time_limit && res->hit_time_limit);
    if (case_rc == static_cast<int>(svpp::ExitCode::kTimeLimit)) {
      any_strict_incomplete = true;
    } else if (case_rc == static_cast<int>(svpp::ExitCode::kRuntime)) {
      any_fail = true;
    } else if (outcome.verdict == RunVerdict::kIncomplete && !res->hit_time_limit) {
      any_unexpected_incomplete = true;
    }
    std::string combined_out = std::move(res->stdout_text);
    if (!vpi_log.empty()) {
      combined_out.append(vpi_log);
    }
    results.push_back(JunitTestCase{
        .classname = "svpp.batch",
        .name = case_name,
        .verdict = outcome.verdict,
        .wall_us = static_cast<uint64_t>(dt),
        .failure_message = std::move(outcome.detail),
        .stdout_text = std::move(combined_out),
    });
  };

  if (!suites.empty()) {
    for (const auto& s : suites) {
      const auto ct0 = std::chrono::steady_clock::now();
      std::vector<std::filesystem::path> files = in.files;
      files.push_back(s.file);
      svpp::frontend::CompileOptions suite_comp = in.comp_opts;
      if (auto ust = PrepareUvmCompileInputs(argv[0], cov_uvm_opts, suite_comp, files, sim_only);
          !ust.has_value()) {
        push_fail(s.name, ust.error().Format(), ct0);
        continue;
      }
      auto design = svpp::frontend::CompileFiles(files, suite_comp);
      if (!design.has_value()) {
        push_fail(s.name, design.error().Format(), ct0);
        continue;
      }
      run_single_case(*design, s.name, {}, std::nullopt, ct0);
    }
  } else {
    // Elaborate once, instantiate a fresh `Kernel` per `--run` case (zero re-parse/re-elab).
    if (auto ust = PrepareUvmCompileInputs(argv[0], cov_uvm_opts, in.comp_opts, in.files, sim_only);
        !ust.has_value()) {
      PrintCliError(ust.error(), in.diag_opts, json_mode);
      return static_cast<int>(ust.error().CliExitCode());
    }
    auto design = svpp::frontend::CompileFiles(in.files, in.comp_opts);
    if (!design.has_value()) {
      PrintCliError(design.error(), in.diag_opts, json_mode);
      return static_cast<int>(design.error().CliExitCode());
    }
    for (const auto& r : runs) {
      run_single_case(*design, r.name, r.plusargs, r.seed, std::chrono::steady_clock::now());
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
    CliPrintStdout(FormatBatchJson(results, total_us) + "\n");
  } else {
    size_t pass_cnt = 0;
    for (const auto& tc : results) {
      if (tc.verdict == RunVerdict::kPass) {
        ++pass_cnt;
      }
      const char* status = tc.verdict == RunVerdict::kPass   ? "PASS"
                           : tc.verdict == RunVerdict::kFail ? "FAIL"
                                                             : "INCOMPLETE";
      CliPrintStdout(fmt::format(
          "[{}] {:<32} ({:.2f} ms){}\n", status, tc.name, static_cast<double>(tc.wall_us) / 1000.0,
          tc.verdict == RunVerdict::kPass ? "" : fmt::format(" — {}", tc.failure_message)));
    }
    if (!in.quiet_mode) {
      CliPrintStdout(fmt::format("sv++ batch: {}/{} passed ({:.2f} ms total)\n", pass_cnt,
                                 results.size(), static_cast<double>(total_us) / 1000.0));
    }
  }
  if (const int sig = sig_guard.ReceivedSignal(); sig != 0) {
    return 128 + sig;
  }
  if (any_strict_incomplete) {
    return static_cast<int>(svpp::ExitCode::kTimeLimit);
  }
  if (any_fail || any_unexpected_incomplete) {
    return static_cast<int>(svpp::ExitCode::kRuntime);
  }
  return static_cast<int>(svpp::ExitCode::kOk);
}

}  // namespace svpp::cli
