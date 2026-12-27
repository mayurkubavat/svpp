/// @file main.cpp
/// @brief Unified Pure-C++23 `sv++` Command-Line Interface (`v1.13.1`).
///
/// Default mode is headless CLI simulation (`sv++ [options] <file.sv>...`).
/// Subcommands:
///   - `sv++ analyze|elaborate|simulate`: 3-step separate compilation & snapshot execution.
///   - `sv++ inspect|cone|x-origin|wave-window|diff-traces`: `svpp.evidence/1` seams.
///   - `sv++ diagnose`: local loopback Ollama grounded diagnosis.
///   - `sv++ cosim` / `sv++ cocotb`: lockstep co-sim & Python VPI bridge.
///   - `sv++ cov-merge` / `sv++ cov-report`: UCIS XML coverage merge & reporting.
///   - `sv++ mcp`: 34-tool stdio JSON-RPC 2.0 MCP server.
///   - `sv++ -gui [file.sv]`: safe argv launch of native desktop host (zero shell invocation).
///
/// Exit codes (frozen v1 contract):
///   0 = pass
///   1 = compile / elaboration / lowering error
///   2 = runtime simulation error, `$fatal`, or SVA assertion failure
///   3 = invalid CLI usage, unknown option, or filesystem I/O error
///   4 = unsupported LRM construct (e.g. `rand`/`covergroup` in `--sim-only` builds/mode)
///   5 = watchdog / time-limit / resource-cap / internal error

#include <fmt/format.h>
#include <yyjson.h>

#ifdef _WIN32
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_build_stages.hpp"
#include "cli_compat.hpp"
#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "cli_log.hpp"
#include "cli_log_stream.hpp"
#include "svpp/mcp/server.hpp"
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif
#ifdef SVPP_HAS_LP
#include "svpp/lp/lp_engine.hpp"
#endif

namespace {

/// Spawns `exe` with explicit argument vector (never invoking a shell).
int SpawnAndWait(const std::filesystem::path& exe, const std::vector<std::string>& args) {
  std::vector<std::string> owned;
  owned.reserve(args.size() + 1u);
  owned.push_back(exe.string());
  for (const std::string& a : args) {
    owned.push_back(a);
  }
  std::vector<char*> argv;
  argv.reserve(owned.size() + 1u);
  for (std::string& s : owned) {
    argv.push_back(s.data());
  }
  argv.push_back(nullptr);

#ifdef _WIN32
  const intptr_t rc = ::_spawnv(_P_WAIT, owned[0].c_str(), argv.data());
  return (rc == 0) ? 0 : 1;
#else
  pid_t pid = -1;
  const int rc = ::posix_spawn(&pid, owned[0].c_str(), nullptr, nullptr, argv.data(), environ);
  if (rc != 0) {
    return 1;
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return 1;
  }
  return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
#endif
}

int LaunchGuiHost(const char* argv0, const std::vector<std::filesystem::path>& files) {
  std::error_code ec;
  const auto self_exe = svpp::cli::ResolveSelfExecutablePath(argv0);
  const auto self_dir = self_exe.parent_path();
  const auto sibling_studio = self_dir.parent_path() / "svpp-studio" / "host" / "svpp-studio";
  const auto same_dir_studio = self_dir / "svpp-studio";

  std::vector<std::string> file_args;
  file_args.reserve(files.size());
  for (const auto& f : files) {
    file_args.push_back(f.string());
  }

  if (!self_dir.empty() && std::filesystem::exists(same_dir_studio, ec) && !ec) {
    return SpawnAndWait(same_dir_studio, file_args);
  }
  ec.clear();
  if (!self_dir.empty() && std::filesystem::exists(sibling_studio, ec) && !ec) {
    return SpawnAndWait(sibling_studio, file_args);
  }
#ifdef __APPLE__
  ec.clear();
  if (std::filesystem::exists("/Applications/SV++.app", ec) && !ec) {
    std::vector<std::string> open_args;
    open_args.reserve(file_args.size() + 2u);
    open_args.emplace_back("-a");
    open_args.emplace_back("/Applications/SV++.app");
    for (const std::string& f : file_args) {
      open_args.push_back(f);
    }
    return SpawnAndWait("/usr/bin/open", open_args);
  }
#endif
  fmt::print(stderr, "error: desktop workbench host binary not found\n");
  return static_cast<int>(svpp::ExitCode::kUsage);
}

int HandleMcpSubcommand(int argc, char** argv) {
  std::optional<std::filesystem::path> bridge_dir;
  bool mcp_sim_only = false;
  if (const char* env = std::getenv("SVPP_UI_BRIDGE_DIR"); env != nullptr && env[0] != '\0') {
    bridge_dir = std::filesystem::path(env);
  }
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--ui-bridge-dir") {
      if (i + 1 >= argc) {
        fmt::print(stderr, "error: missing argument for option '--ui-bridge-dir'\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      bridge_dir = std::filesystem::path(argv[++i]);
    } else if (arg == "--sim-only") {
      mcp_sim_only = true;
    } else {
      fmt::print(stderr, "error: unknown option '{}' for 'sv++ mcp'\n", arg);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
  }
  svpp::mcp::SessionFactories factories;
  if (!mcp_sim_only) {
#ifdef SVPP_HAS_CRAVE
    factories.create_solver = [](uint32_t seed, std::string_view solver_name) {
      svpp::crave_adapter::CraveOptions copts;
      copts.seed = seed;
      copts.backend = svpp::crave_adapter::ParseCraveBackend(solver_name)
                          .value_or(svpp::crave_adapter::CraveBackend::kZ3);
      return svpp::crave_adapter::CreateCraveSolver(copts);
    };
#endif
#ifdef SVPP_HAS_FC4SC
    factories.create_coverage = []() { return svpp::fc4sc_adapter::CreateFc4scCollector(); };
#endif
  }
#ifdef SVPP_HAS_LP
  factories.create_power_engine = [](const svpp::sim::LpOptions& lp_opts) {
    return svpp::lp::CreateLpEngine(lp_opts);
  };
#endif
  svpp::mcp::McpServer server(std::move(bridge_dir), std::move(factories));
  return server.RunStdio(std::cin, std::cout);
}

}  // namespace

int main(int argc, char** argv) {
  using namespace svpp::cli;

  if (argc >= 2) {
    const std::string_view sub(argv[1]);
    if (sub == "mcp") {
      return HandleMcpSubcommand(argc, argv);
    }
    if (sub == "check") {
      return HandleCheckSubcommand(argc, argv);
    }
    if (sub == "cov-merge") {
      return HandleCovMergeSubcommand(argc, argv);
    }
    if (sub == "cov-report") {
      return HandleCovReportSubcommand(argc, argv);
    }
    if (sub == "inspect" || sub == "cone" || sub == "x-origin" || sub == "wave-window" ||
        sub == "diff-traces") {
      return HandleEvidenceSubcommand(sub, argc, argv);
    }
    if (sub == "diagnose") {
      return HandleDiagnoseSubcommand(argc, argv);
    }
    if (sub == "cosim") {
      return HandleCosimSubcommand(argc, argv);
    }
    if (sub == "cocotb") {
      return HandleCocotbSubcommand(argc, argv);
    }
    if (sub == "batch") {
      return HandleBatchSubcommand(argc, argv);
    }
    if (sub == "studio") {
      return HandleStudioSubcommand(argc, argv);
    }
    if (sub == "kdb-dump") {
      return HandleKdbDumpSubcommand(argc, argv);
    }
    if (sub == "replay-cex") {
      return HandleReplayCexSubcommand(argc, argv);
    }
    if (sub == "analyze") {
      return HandleAnalyzeSubcommand(argc, argv);
    }
    if (sub == "elaborate") {
      return HandleElaborateSubcommand(argc, argv);
    }
    if (sub == "simulate") {
      return HandleSimulateSubcommand(argc, argv);
    }
  }

  ParsedInputs in;
  svpp::sim::RunOptions run_opts;
  bool json_mode = false;
  bool stats_json = false;
  bool launch_gui = false;
  bool interactive_mode = false;
  bool end_of_options = false;
  TclCliOptions tcl_opts;
  bool sim_only = false;
  std::string solver_name = "z3";
  std::optional<std::filesystem::path> cov_out_path;
  std::optional<std::filesystem::path> fst_path;
  svpp::wavedb::FstDumpFilter fst_filter;
  std::optional<std::filesystem::path> save_ckpt_path;
  std::optional<std::filesystem::path> restart_ckpt_path;
  std::optional<std::filesystem::path> junit_path;
  CovUvmCliOptions cov_uvm_opts;
  std::string backend_name = "scalar";

  PreScanOutputFlags(argc, argv, 1, json_mode, stats_json, in.diag_opts);
  const bool ucli_prescan =
      PreScanHasFlag(argc, argv, 1, "-ucli") || PreScanHasFlag(argc, argv, 1, "--ucli");

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (!end_of_options) {
      if (arg == "--") {
        end_of_options = true;
        continue;
      }
      if (arg == "-h" || arg == "--help") {
        PrintHelp();
        return 0;
      }
      if (arg == "-V" || arg == "--version") {
        fmt::print("sv++ {} (C++23)\n", kSvppVersion);
        return 0;
      }
      if (arg == "-gui" || arg == "--gui") {
        launch_gui = true;
        continue;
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
        if (TryConsumeUcliInputShortFlag(argc, argv, i, !in.files.empty(),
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
              CompatOptionPolicy{
                  .allow_compile_only = true, .allow_quiet = true, .allow_build_out = true})) {
        if (!st.has_value()) {
          PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
          return static_cast<int>(st.error().CliExitCode());
        }
        continue;
      }
      if (!arg.empty() && arg[0] == '-') {
        const svpp::Error err = svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                                  fmt::format("unknown option '{}'", arg));
        PrintCliError(err, in.diag_opts, json_mode || stats_json);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
    }
    svpp::Status c_err = svpp::OkStatus();
    if (TryConsumeExistingCSourceArg(arg, in.cli_cwd, in.c_sources, c_err)) {
      if (!c_err.has_value()) {
        PrintCliError(c_err.error(), in.diag_opts, json_mode || stats_json);
        return static_cast<int>(c_err.error().CliExitCode());
      }
      continue;
    }
    in.files.push_back(ResolveCliPath(in.cli_cwd, arg));
  }

  if (launch_gui) {
    return LaunchGuiHost(argv[0], in.files);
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

  if (in.diag_opts.list_diagnostics) {
    PrintDiagnosticCatalog(in.diag_opts, json_mode || stats_json);
    return static_cast<int>(svpp::ExitCode::kOk);
  }
  // Capture first user-supplied file BEFORE UVM auto-prepend so JUnit names are never `"uvm_pkg"`.
  const std::optional<std::filesystem::path> first_user_file =
      in.files.empty() ? std::nullopt : std::optional<std::filesystem::path>(in.files.front());

  SyncParsedInputsToCovUvm(in, cov_uvm_opts);
  if (auto ust = PrepareUvmCompileInputs(argv[0], cov_uvm_opts, in.comp_opts, in.files, sim_only);
      !ust.has_value()) {
    PrintCliError(ust.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(ust.error().CliExitCode());
  }
  if (in.files.empty() && in.comp_opts.libmap_files.empty()) {
    PrintBriefUsage();
    return static_cast<int>(svpp::ExitCode::kUsage);
  }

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

  if (!sim_only) {
#ifdef SVPP_HAS_CRAVE
    in.comp_opts.features.enable_crv = true;
#endif
#ifdef SVPP_HAS_FC4SC
    in.comp_opts.features.enable_coverage = true;
#endif
  }

  if (auto setup = DiscoverLibrarySetup(in.cli_cwd, in.setup_path); !setup.has_value()) {
    PrintCliError(setup.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(setup.error().CliExitCode());
  } else if (setup->has_value() && !in.comp_opts.timescale_override.has_value() &&
             (*setup)->timebase_exp.has_value()) {
    in.comp_opts.timescale_override = svpp::ir::TimescaleInfo{
        .unit_exp = *(*setup)->timebase_exp,
        .precision_exp = (*setup)->time_resolution_exp.value_or(*(*setup)->timebase_exp),
    };
  }

  const std::filesystem::path eff_build_dir =
      in.build_dir.value_or(in.build_out_path.has_value()
                                ? std::filesystem::path(in.build_out_path->string() + ".svpp_build")
                                : ResolveCliPath(in.cli_cwd, ".svpp_build"));

  if (!in.c_sources.empty()) {
    auto compiled_dpi =
        CompileUserDpiSources(in.c_sources, in.c_flags, in.ld_flags, eff_build_dir, argv[0]);
    if (!compiled_dpi.has_value()) {
      PrintCliError(compiled_dpi.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(compiled_dpi.error().CliExitCode());
    }
    in.sv_libs.push_back(std::move(*compiled_dpi));
  }

  svpp::frontend::CompileResult comp =
      svpp::frontend::CompileFilesWithDiagnostics(in.files, in.comp_opts);
  if (!comp.design.has_value() || comp.diagnostics.HasErrors()) {
    PrintDiagnostics(comp.diagnostics, comp.sources.get(), in.diag_opts, json_mode || stats_json,
                     true);
    PrintWaiverReportIfRequested(comp.diagnostics, in.diag_opts);
    return static_cast<int>(comp.CliExitCode());
  }
  if (!comp.diagnostics.Empty()) {
    PrintDiagnostics(comp.diagnostics, comp.sources.get(), in.diag_opts, false, false);
  }
  PrintWaiverReportIfRequested(comp.diagnostics, in.diag_opts);
  if (in.emit_kdb && (in.build_out_path.has_value() || in.build_dir.has_value())) {
    const std::string stem =
        in.build_out_path.has_value() ? in.build_out_path->stem().string() : "design";
    (void)EmitKdbSnapshotFile(in, eff_build_dir / (stem + ".svkdb"));
  }
  if (in.build_out_path.has_value()) {
    auto snap = BuildSnapshotFromDirectCompile(in, cov_uvm_opts, *comp.design);
    if (!snap.has_value()) {
      PrintCliError(snap.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(snap.error().CliExitCode());
    }
    const std::filesystem::path snap_path =
        eff_build_dir / (in.build_out_path->filename().string() + ".svppsnap");
    // Save snapshot + binary IR cache sidecar (move design temporarily to avoid deep copy).
    snap->design = std::move(*comp.design);
    if (auto sst = SaveSnapshotWithBinaryCache(*snap, snap_path); !sst.has_value()) {
      PrintCliError(sst.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(sst.error().CliExitCode());
    }
    comp.design = std::move(snap->design);
    if (auto lst = EmitExecutableSimLauncher(*in.build_out_path, argv[0], snap_path);
        !lst.has_value()) {
      PrintCliError(lst.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(lst.error().CliExitCode());
    }
    if (!in.run_after_build) {
      return static_cast<int>(svpp::ExitCode::kOk);
    }
  }
  if (in.compile_only) {
    return static_cast<int>(svpp::ExitCode::kOk);
  }

  svpp::ir::SimDesign design = std::move(*comp.design);
  comp = {};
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
  run_opts.stop_flag = sig_guard.StopFlag();

  const bool tcl_active = tcl_opts.Active() || (tcl_opts.ucli_mode && interactive_mode);
  if (tcl_opts.ucli_mode && interactive_mode) {
    tcl_opts.interactive_tcl = true;
  }
  const bool scripted_or_interactive = interactive_mode || tcl_active;
  run_opts.interactive_stop = scripted_or_interactive;

  // Preserve the kernel result for JSON and JUnit even when the CLI requires exit 5.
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
    tcl_ctx.first_user_file = &first_user_file;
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
    if (auto st = sess.fst_writer.Close(); !st.has_value()) {
      PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(st.error().CliExitCode());
    }
  }

  if (!res.has_value()) {
    PrintCliError(res.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(res.error().CliExitCode());
  }

  const bool capped = strict_limit && res->hit_time_limit;
  // A strict timeout never produced a checkpoint or coverage export. Keep that behavior.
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

  const auto outcome = ClassifyRun(design, *res, stream_writer.UvmErrorOverride());
  if (junit_path.has_value()) {
    const std::string tname = ResolveJunitTestName(in, first_user_file);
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
      CliPrintStdout(FormatRunJson(*res, backend_name, outcome, &err) + "\n");
    } else {
      if (!json_mode && !stats_json && in.diag_opts.format == svpp::DiagnosticFormat::kHuman) {
        stream_writer.PrintFallbackStdout(res->stdout_text);
        if (!vpi_log.empty()) {
          CliPrintStdout(vpi_log);
        }
        if (res->assertions_failed > 0u) {
          CliPrintStderr(fmt::format("sv++: fail: {}\n", outcome.detail));
        }
      }
      PrintCliError(err, in.diag_opts, json_mode || stats_json);
    }
    return ExitCodeForRun(outcome, /*strict_time_limit_hit=*/true);
  }

  if (stats_json) {
    CliPrintStdout(FormatStatsJson(design, *res, backend_name, outcome) + "\n");
  } else if (json_mode) {
    CliPrintStdout(FormatRunJson(*res, backend_name, outcome, nullptr) + "\n");
  } else {
    stream_writer.PrintFallbackStdout(res->stdout_text);
    if (!vpi_log.empty()) {
      CliPrintStdout(vpi_log);
    }
    // A checkpointed time slice must concatenate cleanly with its continuation.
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
