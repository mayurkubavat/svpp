/// @file cli_scale_simulate.cpp
/// @brief Step 3 of 3-step separate compilation (`sv++ simulate <snapshot>`) (`apps/svpp`).

#include <fmt/format.h>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_build_stages.hpp"
#include "cli_compat.hpp"
#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "cli_ir_cache.hpp"
#include "cli_log.hpp"
#include "cli_log_stream.hpp"

namespace svpp::cli {

int HandleSimulateSubcommand(int argc, char** argv) {
  ParsedInputs in;
  svpp::sim::RunOptions run_opts;
  CovUvmCliOptions cov_uvm_opts;
  bool json_mode = false;
  bool stats_json = false;
  bool sim_only = false;
  bool interactive_mode = false;
  bool end_of_options = false;
  TclCliOptions tcl_opts;
  std::string solver_name = "z3";
  std::string backend_name = "scalar";
  std::optional<std::filesystem::path> snapshot_path;
  std::optional<std::filesystem::path> save_ckpt_path;
  std::optional<std::filesystem::path> restart_ckpt_path;
  std::optional<std::filesystem::path> cov_out_path;
  std::optional<std::filesystem::path> junit_path;
  std::optional<std::filesystem::path> fst_path;
  svpp::wavedb::FstDumpFilter fst_filter;

  PreScanOutputFlags(argc, argv, 2, json_mode, stats_json, in.diag_opts);
  const bool ucli_prescan =
      PreScanHasFlag(argc, argv, 2, "-ucli") || PreScanHasFlag(argc, argv, 2, "--ucli");

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (!end_of_options) {
      if (arg == "--") {
        end_of_options = true;
        continue;
      }
      if (arg == "-h" || arg == "--help") {
        fmt::print(
            "usage: sv++ simulate <snapshot> [simulation options]\n"
            "  Step 3 of 3-step flow: execute a persisted .svppsnap simulation snapshot.\n"
            "  Supports --seed/-svseed, --solver, --backend, --threads, --max-time,\n"
            "  --strict-time-limit, --vcd, --fst, --fst-depth, --fst-scope, --save, --restart,\n"
            "  --cov-out, --code-cov, --code-cov-json, --ucis, --junit, --vpi, -sv_lib,\n"
            "  --initreg, --initreg-seed, --initreg-config, --require-ir-cache,\n"
            "  -i/--interactive, -do, -input, -ucli, -tcl, -l/--log, --json, --stats-json.\n");
        return 0;
      }
      if (arg == "--sim-only") {
        sim_only = true;
        continue;
      }
      if (arg == "--json") {
        json_mode = true;
        continue;
      }
      if (arg == "--stats-json") {
        stats_json = true;
        continue;
      }
      if (arg == "--strict-time-limit") {
        run_opts.strict_time_limit = true;
        continue;
      }
      std::string_view val;
      svpp::Status opt_err = svpp::OkStatus();
      if (MatchCliFlagValue(argc, argv, i, {"--solver"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        solver_name = std::string(val);
        if (solver_name != "z3" && solver_name != "cudd" && solver_name != "Z3" &&
            solver_name != "CUDD") {
          const auto err = svpp::Error::Make(
              svpp::ErrorCode::kInvalidOption,
              fmt::format("unknown solver '{}' (expected z3 or cudd)", solver_name));
          PrintCliError(err, in.diag_opts, json_mode || stats_json);
          return static_cast<int>(err.CliExitCode());
        }
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--backend"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        backend_name = std::string(val);
        if (backend_name == "scalar") {
          run_opts.backend = svpp::sim::BackendKind::kCpuScalar;
        } else if (backend_name == "parallel") {
          run_opts.backend = svpp::sim::BackendKind::kCpuParallel;
        } else {
          const auto err = svpp::Error::Make(
              svpp::ErrorCode::kInvalidOption,
              fmt::format("unknown backend '{}' (expected scalar or parallel)", backend_name));
          PrintCliError(err, in.diag_opts, json_mode || stats_json);
          return static_cast<int>(err.CliExitCode());
        }
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--threads"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        auto parsed = ParseCliU32("--threads", val);
        if (!parsed.has_value()) {
          PrintCliError(parsed.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(parsed.error().CliExitCode());
        }
        run_opts.threads = *parsed;
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--vcd"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        run_opts.vcd_path = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--fst"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        fst_path = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--fst-depth"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        auto parsed = ParseCliU32("--fst-depth", val);
        if (!parsed.has_value()) {
          PrintCliError(parsed.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(parsed.error().CliExitCode());
        }
        fst_filter.depth = *parsed;
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--fst-scope"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        fst_filter.scope = std::string(val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--cov-out"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        cov_out_path = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--junit"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        junit_path = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--save"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        save_ckpt_path = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--restart"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        restart_ckpt_path = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      std::string tcl_err;
      if (TryConsumeTclOption(argc, argv, i, tcl_opts, tcl_err)) {
        if (!tcl_err.empty()) {
          const auto err = svpp::Error::Make(svpp::ErrorCode::kInvalidOption, tcl_err);
          PrintCliError(err, in.diag_opts, json_mode || stats_json);
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
        continue;
      }
      if (arg == "-i" || arg == "--interactive") {
        std::string ucli_i_err;
        if (TryConsumeUcliInputShortFlag(argc, argv, i, snapshot_path.has_value(),
                                         tcl_opts.ucli_mode || ucli_prescan, tcl_opts,
                                         ucli_i_err)) {
          if (!ucli_i_err.empty()) {
            const auto err = svpp::Error::Make(svpp::ErrorCode::kInvalidOption, ucli_i_err);
            PrintCliError(err, in.diag_opts, json_mode || stats_json);
            return static_cast<int>(svpp::ExitCode::kUsage);
          }
          continue;
        }
        interactive_mode = true;
        continue;
      }
      svpp::Status cov_st = svpp::OkStatus();
      if (TryConsumeCovUvmOption(argc, argv, i, cov_uvm_opts, cov_st)) {
        if (!cov_st.has_value()) {
          PrintCliError(cov_st.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(cov_st.error().CliExitCode());
        }
        continue;
      }
      svpp::Status st = svpp::OkStatus();
      if (TryConsumeCommonOption(
              argc, argv, i, in, run_opts.max_time, st,
              CompatOptionPolicy{.allow_quiet = true, .allow_require_ir_cache = true})) {
        if (!st.has_value()) {
          PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(st.error().CliExitCode());
        }
        continue;
      }
      if (!arg.empty() && arg[0] == '-') {
        const auto err =
            svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                              fmt::format("unknown option '{}' for 'sv++ simulate'", arg));
        PrintCliError(err, in.diag_opts, json_mode || stats_json);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
    }
    if (!snapshot_path.has_value()) {
      snapshot_path = ResolveCliPath(in.cli_cwd, arg);
    } else {
      const auto err = svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption,
          fmt::format("unexpected extra positional argument '{}' for 'sv++ simulate'", arg));
      PrintCliError(err, in.diag_opts, json_mode || stats_json);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
  }

  CliLogTee log_tee;
  if (in.log_path.has_value()) {
    if (auto lst = log_tee.Open(ResolveCliPath(in.cli_cwd, in.log_path->string()));
        !lst.has_value()) {
      PrintCliError(lst.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(lst.error().CliExitCode());
    }
  }

  if (auto tst = ValidateTclCliOptions(tcl_opts); !tst.has_value()) {
    PrintCliError(tst.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(tst.error().CliExitCode());
  }

  if (!snapshot_path.has_value()) {
    CliPrintStderr("usage: sv++ simulate <snapshot> [simulation options]\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  snapshot_path = ResolveCliPath(in.cli_cwd, snapshot_path->string());
  if (cov_out_path.has_value()) {
    cov_out_path = ResolveCliPath(in.cli_cwd, cov_out_path->string());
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
  if (save_ckpt_path.has_value()) {
    save_ckpt_path = ResolveCliPath(in.cli_cwd, save_ckpt_path->string());
  }
  if (restart_ckpt_path.has_value()) {
    restart_ckpt_path = ResolveCliPath(in.cli_cwd, restart_ckpt_path->string());
  }
  bool used_binary_cache = false;
  std::string ir_cache_miss_reason;
  auto snap = LoadSnapshotFast(*snapshot_path, &used_binary_cache, &ir_cache_miss_reason,
                               in.require_ir_cache);
  if (!snap.has_value()) {
    PrintCliError(snap.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(snap.error().CliExitCode());
  }
  CliIrCacheReport ir_cache_report;
  ir_cache_report.used_binary_cache = used_binary_cache;
  ir_cache_report.cache_path = BinaryIrCachePathForSnapshot(*snapshot_path);
  ir_cache_report.status = used_binary_cache ? IrCacheStatus::kHit : IrCacheStatus::kMissFallback;
  ir_cache_report.reason = std::move(ir_cache_miss_reason);
  EmitIrCacheVerboseNote(ir_cache_report, in, json_mode || stats_json);
  MergeSnapshotRuntimeDefaults(snap->runtime_defaults, in, cov_uvm_opts);
  SyncParsedInputsToCovUvm(in, cov_uvm_opts);
  svpp::ir::SimDesign design = std::move(snap->design);
  *snap = {};
  const uint32_t crv_seed = in.seed.value_or(1u);

  ScopedSignalStopGuard sig_guard;
  ApplyRuntimeLimits(in.limits, run_opts);
  for (const std::string& pa : in.plusargs) {
    run_opts.plusargs.push_back(pa);
  }
  PopulateRawArgvWithPlusargs(argc, argv, run_opts);
  if (in.cli_cwd.has_value()) {
    run_opts.work_dir = *in.cli_cwd;
  }
  run_opts.prng_seed = crv_seed;
  run_opts.xprop = in.xprop;
  run_opts.initreg = in.initreg;
  run_opts.stop_flag = sig_guard.StopFlag();

  const bool tcl_active = tcl_opts.Active() || (tcl_opts.ucli_mode && interactive_mode);
  if (tcl_opts.ucli_mode && interactive_mode) {
    tcl_opts.interactive_tcl = true;
  }
  const bool scripted_or_interactive = interactive_mode || tcl_active;
  run_opts.interactive_stop = scripted_or_interactive;

  const bool strict_limit = run_opts.strict_time_limit && !scripted_or_interactive;
  if (strict_limit) {
    run_opts.strict_time_limit = false;
  }

  StreamingLogWriter stream_writer;
  stream_writer.Attach(run_opts,
                       !scripted_or_interactive && !json_mode && !stats_json &&
                           in.diag_opts.format == svpp::DiagnosticFormat::kHuman,
                       junit_path.has_value());

  CliSimSession sess;
  CliSimBootstrapOptions bopts;
  bopts.sim_only = sim_only;
  bopts.crv_seed = crv_seed;
  bopts.solver_name = solver_name;
  bopts.enable_code_cov = cov_uvm_opts.NeedsCodeCoverage();
  bopts.restart_ckpt_path = std::move(restart_ckpt_path);
  bopts.fst_path = fst_path;
  bopts.fst_filter = std::move(fst_filter);
  bopts.attach_fst_recorder = !interactive_mode || tcl_active;
  bopts.attach_vpi_session = tcl_active;
  if (auto bst = BootstrapCliSimSession(design, in, run_opts, bopts, sess); !bst.has_value()) {
    PrintCliError(bst.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(bst.error().CliExitCode());
  }

  if (tcl_active) {
    TclSessionContext tcl_ctx;
    tcl_ctx.vcd_path = &run_opts.vcd_path;
    tcl_ctx.fst_path = &fst_path;
    tcl_ctx.save_ckpt_path = &save_ckpt_path;
    tcl_ctx.cov_out_path = &cov_out_path;
    tcl_ctx.junit_path = &junit_path;
    tcl_ctx.first_user_file = &snapshot_path;
    tcl_ctx.cov_uvm_opts = &cov_uvm_opts;
    tcl_ctx.sig_guard = &sig_guard;
    tcl_ctx.backend_name = backend_name;
    tcl_ctx.json_mode = json_mode;
    tcl_ctx.stats_json = stats_json;
    tcl_ctx.quiet_mode = in.quiet_mode;
    return RunTclControlSession(design, sess, in, tcl_opts, tcl_ctx);
  }

  if (interactive_mode) {
    return RunCliInteractiveSession(design, sess, in, run_opts, fst_path, save_ckpt_path,
                                    json_mode || stats_json);
  }

  std::string vpi_log;
  auto res = RunWithOptionalVpi(design, *sess.kernel, in, argc, argv, vpi_log);
  stream_writer.Finish();
  sess.kernel->SetPhaseHook(nullptr);
  if (fst_path.has_value()) {
    if (auto fst_st = sess.fst_writer.Close(); !fst_st.has_value()) {
      PrintCliError(fst_st.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(fst_st.error().CliExitCode());
    }
  }
  if (!res.has_value()) {
    PrintCliError(res.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(res.error().CliExitCode());
  }

  const bool capped = strict_limit && res->hit_time_limit;
  if (!capped) {
    if (save_ckpt_path.has_value()) {
      if (auto st = sess.kernel->SaveCheckpoint(*save_ckpt_path); !st.has_value()) {
        PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
        return static_cast<int>(st.error().CliExitCode());
      }
    }
    if (cov_out_path.has_value()) {
      if (sess.cov_collector == nullptr) {
        CliPrintStderr(
            "error: --cov-out requires FC4SC coverage support (disabled in --sim-only mode)\n");
        return static_cast<int>(svpp::ExitCode::kUnsupported);
      }
      if (auto st = sess.cov_collector->SaveUcis(cov_out_path->string()); !st.has_value()) {
        PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
        return static_cast<int>(st.error().CliExitCode());
      }
    }
    std::optional<svpp::sim::ExclusionSet> cm_hier_excl;
    if (in.cm_hier_path.has_value()) {
      auto parsed = ParseCmHierFile(*in.cm_hier_path, design);
      if (!parsed.has_value()) {
        PrintCliError(parsed.error(), in.diag_opts, json_mode || stats_json);
        return static_cast<int>(parsed.error().CliExitCode());
      }
      cm_hier_excl = std::move(*parsed);
    }
    if (auto cst = EmitCodeCovAndUcisOutputs(
            cov_uvm_opts, sess.code_cov.get(), sess.cov_collector.get(), *sess.kernel,
            json_mode || stats_json, cm_hier_excl.has_value() ? &*cm_hier_excl : nullptr);
        !cst.has_value()) {
      PrintCliError(cst.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(cst.error().CliExitCode());
    }
  }

  const RunOutcome outcome = ClassifyRun(design, *res, stream_writer.UvmErrorOverride());
  if (junit_path.has_value()) {
    const std::string tname = ResolveJunitTestName(in, snapshot_path);
    const std::vector<JunitTestCase> cases = {JunitTestCase{
        .classname = "svpp",
        .name = tname,
        .verdict = outcome.verdict,
        .wall_us = res->wall_us,
        .failure_message = outcome.detail,
        .stdout_text = res->stdout_text,
    }};
    if (auto jst = WriteJunitReport(*junit_path, "svpp", cases); !jst.has_value()) {
      PrintCliError(jst.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(jst.error().CliExitCode());
    }
  }
  if (capped) {
    const auto err =
        svpp::Error::Make(svpp::ErrorCode::kTimeLimit,
                          fmt::format("simulation reached --max-time {}", res->end_time));
    if ((json_mode || stats_json) && in.diag_opts.format == svpp::DiagnosticFormat::kHuman) {
      PrintAnnotatedJsonLine(FormatRunJson(*res, backend_name, outcome, &err), ir_cache_report);
    } else {
      if (!json_mode && !stats_json && in.diag_opts.format == svpp::DiagnosticFormat::kHuman) {
        stream_writer.PrintFallbackStdout(res->stdout_text);
        if (!vpi_log.empty()) {
          CliPrintStdout(vpi_log);
        }
        if (res->assertions_failed_unhandled > 0u) {
          CliPrintStderr(fmt::format("sv++: fail: {}\n", outcome.detail));
        }
      }
      PrintCliError(err, in.diag_opts, json_mode || stats_json);
    }
    return ExitCodeForRun(outcome, /*strict_time_limit_hit=*/true);
  }

  if (json_mode) {
    PrintAnnotatedJsonLine(FormatRunJson(*res, backend_name, outcome, nullptr), ir_cache_report);
  } else if (stats_json) {
    PrintAnnotatedJsonLine(FormatStatsJson(design, *res, backend_name, outcome), ir_cache_report);
  } else {
    stream_writer.PrintFallbackStdout(res->stdout_text);
    if (!vpi_log.empty()) {
      CliPrintStdout(vpi_log);
    }
    EmitRunVerdictStderr(*res, outcome, save_ckpt_path.has_value(), in.quiet_mode);
  }
  if (const int sig = sig_guard.ReceivedSignal(); sig != 0) {
    if (!json_mode && !stats_json) {
      CliPrintStderr(fmt::format(
          "sv++: interrupted by signal {} at t={}; outputs flushed cleanly\n", sig, res->end_time));
    }
    return 128 + sig;
  }
  return ExitCodeForRun(outcome, /*strict_time_limit_hit=*/false);
}

}  // namespace svpp::cli
