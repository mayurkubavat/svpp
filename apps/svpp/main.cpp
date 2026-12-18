// =============================================================================
// apps/svpp/main.cpp — Unified Pure-C++23 `sv++` Command-Line Interface (`v0.8.0`)
// =============================================================================
//
// Default mode is headless CLI simulation (`sv++ [options] <file.sv>...`).
// Subcommands:
//   sv++ inspect     <file.sv|trace.vcd> ...  — Seam 1: InspectState (`svpp.evidence/1`)
//   sv++ cone        <file.sv> --signal ...   — Seam 2: ActiveDriverCone (`svpp.evidence/1`)
//   sv++ x-origin    <file.sv> --signal ...   — Seam 3: FindXOrigin (`svpp.evidence/1`)
//   sv++ wave-window <file.sv|trace.vcd> ...  — Seam 4: QueryWaveWindow (`svpp.evidence/1`)
//   sv++ diff-traces <lhs> <rhs> ...          — Seam 5: DiffTraces (`svpp.evidence/1`)
//   sv++ diagnose    <file.sv> ...            — Local loopback Ollama grounded diagnosis
//   sv++ cosim       <dut.sv> ...             — Lockstep co-sim & XGuard verification
//   sv++ cocotb      <file.sv>... --module M  — Real Python `@cocotb.test()` execution via VPI
//   sv++ cov-merge   <a.xml> <b.xml> -o out   — Merge UCIS XML coverage databases
//   sv++ cov-report  <db.xml> [--json]        — Summarize UCIS XML coverage database
//   sv++ mcp         [--ui-bridge-dir <dir>]  — 28-tool stdio JSON-RPC 2.0 MCP server
//   sv++ -gui        [file.sv]                — Launch native SV++ Studio GUI host
//
// Exit codes (frozen v0.9.0 contract):
//   0 = pass
//   1 = compile / elaboration / lowering error
//   2 = runtime simulation error, `$fatal`, or SVA assertion failure
//   3 = invalid CLI usage, unknown option, or filesystem I/O error
//   4 = unsupported LRM construct (e.g. `rand`/`covergroup` in `--sim-only` builds/mode)
//   5 = watchdog / time-limit / resource-cap / internal error
// =============================================================================

#include <fmt/format.h>
#include <yyjson.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "svpp/dpi/dpi.hpp"
#include "svpp/mcp/server.hpp"
#include "svpp/sc/cosim.hpp"
#include "svpp/vpi/vpi.hpp"
#include "svpp/wavedb/fst.hpp"
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif
#ifdef SVPP_HAS_LP
#include "svpp/lp/lp_engine.hpp"
#endif

namespace svpp::cli {

namespace {

class WaveDbRefAdapter final : public svpp::sc::ScModelAdapter {
 public:
  explicit WaveDbRefAdapter(const svpp::wavedb::WaveDb& ref_db) : ref_db_(ref_db) {}
  void WritePort(std::string_view /*sc_port*/, const svpp::Logic4& /*value*/) override {}
  void AdvanceTo(uint64_t target_time) override { cur_time_ = target_time; }
  std::optional<svpp::Logic4> ReadPort(std::string_view sc_port) const override {
    if (const auto tv = ref_db_.ValueAtPath(sc_port, cur_time_); tv.has_value()) {
      return tv->value;
    }
    return std::nullopt;
  }

 private:
  const svpp::wavedb::WaveDb& ref_db_;
  uint64_t cur_time_ = 0;
};

}  // namespace

int HandleCosimSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  std::optional<std::filesystem::path> ref_path;
  bool strict_xguard = false;
  std::vector<svpp::sc::PortBinding> bindings;

  for (int i = 2; i < argc; ++i) {
    svpp::Status st = svpp::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        fmt::print(stderr, "{}\n", st.error().Format());
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    const std::string_view arg(argv[i]);
    if (arg == "--ref" && i + 1 < argc) {
      ref_path = argv[++i];
    } else if (arg == "--strict-xguard") {
      strict_xguard = true;
    } else if (arg == "--bind" && i + 1 < argc) {
      // Format: sv_path[:sc_port[:in|out[:2state|4state]]]
      std::string_view spec(argv[++i]);
      std::vector<std::string> parts;
      size_t start = 0;
      while (start <= spec.size()) {
        const size_t colon = spec.find(':', start);
        if (colon == std::string_view::npos) {
          parts.emplace_back(spec.substr(start));
          break;
        }
        parts.emplace_back(spec.substr(start, colon - start));
        start = colon + 1;
      }
      if (!parts.empty() && !parts[0].empty()) {
        svpp::sc::PortBinding b;
        b.sv_path = parts[0];
        b.sc_port = (parts.size() > 1 && !parts[1].empty()) ? parts[1] : parts[0];
        b.sv_to_sc = (parts.size() > 2 && parts[2] == "in");
        b.sc_is_2state = (parts.size() <= 3 || parts[3] != "4state");
        bindings.push_back(std::move(b));
      }
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'sv++ cosim'\n", arg);
      return static_cast<int>(svpp::ExitCode::kUsage);
    } else {
      in.files.emplace_back(in.cli_cwd.has_value() && std::filesystem::path(arg).is_relative()
                                ? (*in.cli_cwd / arg)
                                : std::filesystem::path(arg));
    }
  }

  if (in.files.empty() && in.comp_opts.libmap_files.empty()) {
    fmt::print(stderr, "usage: sv++ cosim <dut.sv> [--ref <ref.sv|ref.vcd>] [--bind ...]\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  auto design = svpp::frontend::CompileFiles(in.files, in.comp_opts);
  if (!design.has_value()) {
    fmt::print(stderr, "{}\n", design.error().Format());
    return static_cast<int>(design.error().CliExitCode());
  }

  svpp::wavedb::WaveDb ref_db;
  if (ref_path.has_value()) {
    auto loaded = LoadWaveDbFromPath(*ref_path, in.comp_opts, max_time, in.limits);
    if (!loaded.has_value()) {
      fmt::print(stderr, "{}\n", loaded.error().Format());
      return static_cast<int>(loaded.error().CliExitCode());
    }
    ref_db = std::move(*loaded);
  }

  // Auto-bind common top signals when no explicit `--bind` flags are given.
  if (bindings.empty()) {
    for (const svpp::ir::SimSignal& s : design->signals) {
      if (!ref_path.has_value() || ref_db.FindSignal(s.full_path).has_value()) {
        bindings.push_back(svpp::sc::PortBinding{
            .sv_path = s.full_path,
            .sc_port = s.full_path,
            .width = s.width,
            .sv_to_sc = false,
            .sc_is_2state = true,
        });
      }
    }
  } else {
    for (auto& b : bindings) {
      if (const auto sid = design->FindSignal(b.sv_path); sid.has_value()) {
        b.width = design->signals[sid->Index()].width;
      }
    }
  }

  WaveDbRefAdapter adapter(ref_db);
  svpp::sc::CosimCoordinator coord(*design, adapter, std::move(bindings),
                                   strict_xguard ? svpp::sc::XGuardMode::kStrictError
                                                 : svpp::sc::XGuardMode::kWarnAndCoerceZero);
  ScopedSignalStopGuard sig_guard;
  svpp::sim::RunOptions ropts;
  ropts.max_time = max_time;
  ropts.xprop = in.xprop;
  ApplyRuntimeLimits(in.limits, ropts);
  ropts.stop_flag = sig_guard.StopFlag();
  auto rep = coord.Run(ropts);
  if (!rep.has_value()) {
    fmt::print(stderr, "{}\n", rep.error().Format());
    return static_cast<int>(rep.error().CliExitCode());
  }

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.cosim/1");
  yyjson_mut_obj_add_bool(doc, root, "equivalent", rep->equivalent);
  yyjson_mut_obj_add_uint(doc, root, "end_time", rep->end_time);
  yyjson_mut_obj_add_uint(doc, root, "x_violation_count", rep->x_violations.size());
  yyjson_mut_val* xarr = yyjson_mut_arr(doc);
  for (const auto& xv : rep->x_violations) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "time", xv.time);
    yyjson_mut_obj_add_strncpy(doc, o, "sv_signal", xv.sv_signal.data(), xv.sv_signal.size());
    yyjson_mut_obj_add_strncpy(doc, o, "sc_port", xv.sc_port.data(), xv.sc_port.size());
    yyjson_mut_obj_add_strncpy(doc, o, "sv_value", xv.sv_value.data(), xv.sv_value.size());
    yyjson_mut_arr_append(xarr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "x_violations", xarr);
  const std::string diff_json = rep->diff_packet.ToJson();
  if (yyjson_doc* ddoc = yyjson_read(diff_json.data(), diff_json.size(), 0); ddoc != nullptr) {
    yyjson_mut_obj_add_val(doc, root, "diff", yyjson_val_mut_copy(doc, yyjson_doc_get_root(ddoc)));
    yyjson_doc_free(ddoc);
  }
  fmt::print("{}\n", WriteMut(doc));
  if (const int sig = sig_guard.ReceivedSignal(); sig != 0) {
    return 128 + sig;
  }
  return 0;
}

int HandleCocotbSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  std::string py_module;
  std::optional<std::filesystem::path> py_bin;
  std::optional<std::filesystem::path> py_path;
  std::optional<std::filesystem::path> vcd_path;
  std::optional<std::filesystem::path> fst_path;
  svpp::wavedb::FstDumpFilter fst_filter;

  for (int i = 2; i < argc; ++i) {
    svpp::Status st = svpp::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        fmt::print(stderr, "{}\n", st.error().Format());
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    const std::string_view arg(argv[i]);
    if ((arg == "--module" || arg == "-m") && i + 1 < argc) {
      py_module = argv[++i];
    } else if (arg == "--python" && i + 1 < argc) {
      py_bin = argv[++i];
    } else if (arg == "--pythonpath" && i + 1 < argc) {
      py_path = argv[++i];
    } else if (arg == "--vcd" && i + 1 < argc) {
      vcd_path = argv[++i];
    } else if (arg == "--fst" && i + 1 < argc) {
      fst_path = argv[++i];
    } else if (arg == "--fst-depth" && i + 1 < argc) {
      fst_filter.depth = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "--fst-scope" && i + 1 < argc) {
      fst_filter.scope = argv[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'sv++ cocotb'\n", arg);
      return static_cast<int>(svpp::ExitCode::kUsage);
    } else {
      in.files.emplace_back(in.cli_cwd.has_value() && std::filesystem::path(arg).is_relative()
                                ? (*in.cli_cwd / arg)
                                : std::filesystem::path(arg));
    }
  }

  if (in.files.empty() || py_module.empty()) {
    fmt::print(stderr, "usage: sv++ cocotb <file.sv>... --module <py_mod> [--pythonpath <dir>]\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  auto env = svpp::vpi::DiscoverCocotbEnv(py_bin);
  if (!env.has_value()) {
    fmt::print(stderr, "{}\n", env.error().Format());
    return static_cast<int>(env.error().CliExitCode());
  }
  auto design = svpp::frontend::CompileFiles(in.files, in.comp_opts);
  if (!design.has_value()) {
    fmt::print(stderr, "{}\n", design.error().Format());
    return static_cast<int>(design.error().CliExitCode());
  }
  if (in.timescale_override.has_value()) {
    design->timescale = *in.timescale_override;
  }

  ScopedSignalStopGuard sig_guard;
  svpp::sim::RunOptions ropts;
  ropts.max_time = max_time;
  ropts.vcd_path = vcd_path;
  ropts.plusargs = in.plusargs;
  ropts.xprop = in.xprop;
  ApplyRuntimeLimits(in.limits, ropts);
  ropts.stop_flag = sig_guard.StopFlag();
  svpp::sim::Kernel kernel(*design, ropts);

  auto lp_engine_res = MakePowerEngineIfConfigured(in);
  if (!lp_engine_res.has_value()) {
    fmt::print(stderr, "{}\n", lp_engine_res.error().Format());
    return static_cast<int>(lp_engine_res.error().CliExitCode());
  }
  std::unique_ptr<svpp::sim::PowerIntentEngine> lp_engine = std::move(*lp_engine_res);
  if (lp_engine != nullptr) {
    kernel.SetPowerIntentEngine(lp_engine.get());
  }

  svpp::dpi::DpiRuntime dpi;
  if (!in.sv_libs.empty()) {
    for (const auto& lib : in.sv_libs) {
      if (auto st = dpi.LoadLibrary(lib); !st.has_value()) {
        fmt::print(stderr, "{}\n", st.error().Format());
        return static_cast<int>(st.error().CliExitCode());
      }
    }
    dpi.Attach(*design, kernel);
  }

  svpp::wavedb::FstWriter fst_writer;
  std::unique_ptr<svpp::wavedb::FstRecorder> fst_rec;
  if (fst_path.has_value()) {
    fst_filter.timescale_exp = static_cast<int8_t>(design->timescale.precision_exp);
    if (auto st = fst_writer.Open(*fst_path, *design, fst_filter); !st.has_value()) {
      fmt::print(stderr, "{}\n", st.error().Format());
      return static_cast<int>(st.error().CliExitCode());
    }
    fst_rec = std::make_unique<svpp::wavedb::FstRecorder>(fst_writer, *design);
    fst_rec->CaptureInitial(kernel.State());
    kernel.SetPhaseHook(fst_rec.get());
  }

  std::vector<std::string> vlog_args;
  vlog_args.reserve(static_cast<size_t>(argc));
  for (int i = 0; i < argc; ++i) {
    vlog_args.emplace_back(argv[i]);
  }

  const char* res_env = std::getenv("COCOTB_RESULTS_FILE");
  const std::filesystem::path results_xml = (res_env != nullptr && res_env[0] != '\0')
                                                ? std::filesystem::path(res_env)
                                                : std::filesystem::path("results.xml");
  std::error_code ec;
  const auto pre_mtime = std::filesystem::exists(results_xml, ec)
                             ? std::optional(std::filesystem::last_write_time(results_xml, ec))
                             : std::nullopt;

  svpp::vpi::VpiSession vpi(*design, kernel);
  vpi.SetProductVersion(std::string(kSvppVersion));
  vpi.SetVlogArgs(std::move(vlog_args));
  for (const auto& vlib : in.vpi_libs) {
    if (auto st = vpi.LoadPlugin(vlib); !st.has_value()) {
      fmt::print(stderr, "{}\n", st.error().Format());
      return static_cast<int>(st.error().CliExitCode());
    }
  }
  if (auto st = vpi.LoadCocotb(*env, py_module, py_path); !st.has_value()) {
    fmt::print(stderr, "{}\n", st.error().Format());
    return static_cast<int>(st.error().CliExitCode());
  }
  auto res = vpi.Run();
  if (fst_path.has_value()) {
    (void)fst_writer.Close();
  }
  if (!res.has_value()) {
    fmt::print(stderr, "{}\n", res.error().Format());
    return static_cast<int>(res.error().CliExitCode());
  }
  if (!res->stdout_text.empty()) {
    fmt::print("{}", res->stdout_text);
  }
  if (!vpi.VpiLog().empty()) {
    fmt::print("{}", vpi.VpiLog());
  }
  if (const int sig = sig_guard.ReceivedSignal(); sig != 0) {
    return 128 + sig;
  }
  if (std::filesystem::exists(results_xml, ec)) {
    const auto post_mtime = std::filesystem::last_write_time(results_xml, ec);
    if (!pre_mtime.has_value() || post_mtime != *pre_mtime) {
      std::ifstream xml_in(results_xml);
      std::string xml_text((std::istreambuf_iterator<char>(xml_in)),
                           std::istreambuf_iterator<char>());
      if (xml_text.find("<failure") != std::string::npos ||
          xml_text.find("<error") != std::string::npos) {
        return static_cast<int>(svpp::ExitCode::kRuntime);
      }
    }
  }
  return 0;
}

}  // namespace svpp::cli

int main(int argc, char** argv) {
  using namespace svpp::cli;

  if (argc >= 2) {
    const std::string_view sub(argv[1]);
    if (sub == "mcp") {
      std::optional<std::filesystem::path> bridge_dir;
      bool mcp_sim_only = false;
      if (const char* env = std::getenv("SVPP_UI_BRIDGE_DIR"); env != nullptr && env[0] != '\0') {
        bridge_dir = std::filesystem::path(env);
      }
      for (int i = 2; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--ui-bridge-dir" && i + 1 < argc) {
          bridge_dir = std::filesystem::path(argv[++i]);
        } else if (std::string_view(argv[i]) == "--sim-only") {
          mcp_sim_only = true;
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
  bool sim_only = false;
  uint32_t crv_seed = 1;
  std::string solver_name = "z3";
  std::optional<std::filesystem::path> cov_out_path;
  std::optional<std::filesystem::path> fst_path;
  svpp::wavedb::FstDumpFilter fst_filter;
  std::optional<std::filesystem::path> save_ckpt_path;
  std::optional<std::filesystem::path> restart_ckpt_path;
  std::optional<std::filesystem::path> junit_path;
  CovUvmCliOptions cov_uvm_opts;
  std::string backend_name = "scalar";

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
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
    if (arg == "--seed" && i + 1 < argc) {
      crv_seed = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
      continue;
    }
    if (arg == "--solver" && i + 1 < argc) {
      solver_name = argv[++i];
      if (solver_name != "z3" && solver_name != "cudd" && solver_name != "Z3" &&
          solver_name != "CUDD") {
        fmt::print(stderr, "error: unknown solver '{}' (expected z3 or cudd)\n", solver_name);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      continue;
    }
    if (arg == "--cov-out" && i + 1 < argc) {
      cov_out_path = argv[++i];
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
    if (arg == "--junit" && i + 1 < argc) {
      junit_path = argv[++i];
      continue;
    }
    if (arg == "--strict-time-limit") {
      run_opts.strict_time_limit = true;
      continue;
    }
    if (arg == "--backend" && i + 1 < argc) {
      backend_name = argv[++i];
      if (backend_name == "scalar") {
        run_opts.backend = svpp::sim::BackendKind::kCpuScalar;
      } else if (backend_name == "parallel") {
        run_opts.backend = svpp::sim::BackendKind::kCpuParallel;
      } else {
        fmt::print(stderr, "error: unknown backend '{}' (expected scalar or parallel)\n",
                   backend_name);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      continue;
    }
    if (arg == "--threads" && i + 1 < argc) {
      run_opts.threads = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
      continue;
    }
    if (arg == "--vcd" && i + 1 < argc) {
      run_opts.vcd_path = argv[++i];
      continue;
    }
    if (arg == "--fst" && i + 1 < argc) {
      fst_path = argv[++i];
      continue;
    }
    if (arg == "--fst-depth" && i + 1 < argc) {
      fst_filter.depth = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
      continue;
    }
    if (arg == "--fst-scope" && i + 1 < argc) {
      fst_filter.scope = argv[++i];
      continue;
    }
    if (arg == "-i" || arg == "--interactive") {
      interactive_mode = true;
      continue;
    }
    if (arg == "--save" && i + 1 < argc) {
      save_ckpt_path = argv[++i];
      continue;
    }
    if (arg == "--restart" && i + 1 < argc) {
      restart_ckpt_path = argv[++i];
      continue;
    }
    if (TryConsumeCovUvmOption(argc, argv, i, cov_uvm_opts, run_opts)) {
      continue;
    }
    svpp::Status st = svpp::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, run_opts.max_time, st)) {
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
    in.files.emplace_back(in.cli_cwd.has_value() && std::filesystem::path(arg).is_relative()
                              ? (*in.cli_cwd / arg)
                              : std::filesystem::path(arg));
  }

  if (launch_gui) {
    std::error_code ec;
    const auto self_dir = std::filesystem::canonical(argv[0], ec).parent_path();
    const auto sibling_studio = self_dir.parent_path() / "svpp-studio" / "host" / "svpp-studio";
    const auto same_dir_studio = self_dir / "svpp-studio";
    std::string extra;
    for (const auto& f : in.files) {
      extra += " \"" + f.string() + "\"";
    }
    if (std::filesystem::exists(same_dir_studio, ec)) {
      return std::system(("\"" + same_dir_studio.string() + "\"" + extra).c_str()) == 0 ? 0 : 1;
    }
    if (std::filesystem::exists(sibling_studio, ec)) {
      return std::system(("\"" + sibling_studio.string() + "\"" + extra).c_str()) == 0 ? 0 : 1;
    }
#ifdef __APPLE__
    if (std::filesystem::exists("/Applications/SV++.app", ec)) {
      return std::system("open -a /Applications/SV++.app") == 0 ? 0 : 1;
    }
#endif
    fmt::print(stderr, "error: svpp-studio GUI host binary not found\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }

  if (in.files.empty() && in.comp_opts.libmap_files.empty()) {
    PrintBriefUsage();
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  if (in.enable_uvm) {
    cov_uvm_opts.enable_uvm = true;
  }
  if (auto ust = PrepareUvmCompileInputs(argv[0], cov_uvm_opts, in.comp_opts, in.files);
      !ust.has_value()) {
    PrintCliError(ust.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(ust.error().CliExitCode());
  }

  if (!sim_only) {
#ifdef SVPP_HAS_CRAVE
    in.comp_opts.features.enable_crv = true;
#endif
#ifdef SVPP_HAS_FC4SC
    in.comp_opts.features.enable_coverage = true;
#endif
  }

  svpp::frontend::CompileResult comp =
      svpp::frontend::CompileFilesWithDiagnostics(in.files, in.comp_opts);
  if (!comp.design.has_value() || comp.diagnostics.HasErrors()) {
    PrintDiagnostics(comp.diagnostics, comp.sources.get(), in.diag_opts, json_mode || stats_json,
                     true);
    return static_cast<int>(comp.CliExitCode());
  }
  if (!comp.diagnostics.Empty()) {
    PrintDiagnostics(comp.diagnostics, comp.sources.get(), in.diag_opts, false, false);
  }
  svpp::ir::SimDesign design = std::move(*comp.design);
  if (in.timescale_override.has_value()) {
    design.timescale = *in.timescale_override;
  }

  ScopedSignalStopGuard sig_guard;
  ApplyRuntimeLimits(in.limits, run_opts);
  for (const std::string& pa : in.plusargs) {
    run_opts.plusargs.push_back(pa);
  }
  run_opts.prng_seed = crv_seed;
  run_opts.xprop = in.xprop;
  run_opts.stop_flag = sig_guard.StopFlag();

  // Preserve the kernel result for JSON and JUnit even when the CLI requires exit 5.
  const bool strict_limit = run_opts.strict_time_limit && !interactive_mode;
  if (strict_limit) {
    run_opts.strict_time_limit = false;
  }
  svpp::sim::Kernel kernel(design, run_opts);
  std::unique_ptr<svpp::sim::CodeCoverageCollector> code_cov;
  if (cov_uvm_opts.NeedsCodeCoverage()) {
    code_cov = std::make_unique<svpp::sim::CodeCoverageCollector>(design);
    kernel.SetCodeCoverageCollector(code_cov.get());
  }

  auto lp_engine_res = MakePowerEngineIfConfigured(in);
  if (!lp_engine_res.has_value()) {
    PrintCliError(lp_engine_res.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(lp_engine_res.error().CliExitCode());
  }
  std::unique_ptr<svpp::sim::PowerIntentEngine> lp_engine = std::move(*lp_engine_res);
  if (lp_engine != nullptr) {
    kernel.SetPowerIntentEngine(lp_engine.get());
  }

  std::unique_ptr<svpp::sim::ConstraintSolver> crv_solver;
  std::unique_ptr<svpp::sim::CoverageCollector> cov_collector;
  if (!sim_only) {
#ifdef SVPP_HAS_CRAVE
    svpp::crave_adapter::CraveOptions copts;
    copts.seed = crv_seed;
    copts.backend = svpp::crave_adapter::ParseCraveBackend(solver_name)
                        .value_or(svpp::crave_adapter::CraveBackend::kZ3);
    crv_solver = svpp::crave_adapter::CreateCraveSolver(copts);
    if (crv_solver != nullptr) {
      kernel.SetConstraintSolver(crv_solver.get());
    }
#else
    (void)crv_seed;
#endif
#ifdef SVPP_HAS_FC4SC
    cov_collector = svpp::fc4sc_adapter::CreateFc4scCollector();
    if (cov_collector != nullptr) {
      kernel.SetCoverageCollector(cov_collector.get());
    }
#endif
  }

  svpp::dpi::DpiRuntime dpi;
  if (!in.sv_libs.empty()) {
    for (const auto& lib : in.sv_libs) {
      if (auto st = dpi.LoadLibrary(lib); !st.has_value()) {
        PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
        return static_cast<int>(st.error().CliExitCode());
      }
    }
    dpi.Attach(design, kernel);
  }

  if (restart_ckpt_path.has_value()) {
    if (auto st = kernel.LoadCheckpoint(*restart_ckpt_path); !st.has_value()) {
      PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(st.error().CliExitCode());
    }
  }

  svpp::wavedb::FstWriter fst_writer;
  std::unique_ptr<svpp::wavedb::FstRecorder> fst_rec;
  if (fst_path.has_value()) {
    fst_filter.timescale_exp = static_cast<int8_t>(design.timescale.precision_exp);
    if (auto st = fst_writer.Open(*fst_path, design, fst_filter); !st.has_value()) {
      PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(st.error().CliExitCode());
    }
  }

  if (interactive_mode) {
    svpp::wavedb::WaveDb interactive_db;
    ApplyWaveDbLimit(in.limits, interactive_db);
    svpp::wavedb::WaveDbRecorder db_rec(interactive_db, design);
    db_rec.CaptureInitial(kernel.State());
    if (fst_path.has_value()) {
      fst_rec = std::make_unique<svpp::wavedb::FstRecorder>(fst_writer, design, &db_rec);
      fst_rec->CaptureInitial(kernel.State());
      kernel.SetPhaseHook(fst_rec.get());
    } else {
      kernel.SetPhaseHook(&db_rec);
    }
    const int rc = RunInteractiveConsole(design, kernel, interactive_db, std::cin, std::cout);
    if (fst_path.has_value()) {
      (void)fst_writer.Close();
    }
    if (save_ckpt_path.has_value()) {
      if (auto st = kernel.SaveCheckpoint(*save_ckpt_path); !st.has_value()) {
        PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
        return static_cast<int>(st.error().CliExitCode());
      }
    }
    return rc;
  }

  if (fst_path.has_value()) {
    fst_rec = std::make_unique<svpp::wavedb::FstRecorder>(fst_writer, design);
    fst_rec->CaptureInitial(kernel.State());
    kernel.SetPhaseHook(fst_rec.get());
  }

  svpp::Result<svpp::sim::RunResult> res = svpp::sim::RunResult{};
  std::string vpi_log;
  if (!in.vpi_libs.empty()) {
    std::vector<std::string> vlog_args;
    vlog_args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
      vlog_args.emplace_back(argv[i]);
    }
    svpp::vpi::VpiSession vpi(design, kernel);
    vpi.SetProductVersion(std::string(kSvppVersion));
    vpi.SetVlogArgs(std::move(vlog_args));
    for (const auto& vlib : in.vpi_libs) {
      if (auto st = vpi.LoadPlugin(vlib); !st.has_value()) {
        PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
        return static_cast<int>(st.error().CliExitCode());
      }
    }
    res = vpi.Run();
    vpi_log = vpi.VpiLog();
  } else {
    res = kernel.Run();
  }

  if (fst_path.has_value()) {
    if (auto st = fst_writer.Close(); !st.has_value()) {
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
      if (auto st = kernel.SaveCheckpoint(*save_ckpt_path); !st.has_value()) {
        PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
        return static_cast<int>(st.error().CliExitCode());
      }
    }

    if (cov_out_path.has_value()) {
      if (cov_collector == nullptr) {
        fmt::print(
            stderr,
            "error: --cov-out requires FC4SC coverage support (disabled in --sim-only mode)\n");
        return static_cast<int>(svpp::ExitCode::kUnsupported);
      }
      if (auto st = cov_collector->SaveUcis(cov_out_path->string()); !st.has_value()) {
        PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
        return static_cast<int>(st.error().CliExitCode());
      }
    }

    if (auto cst = EmitCodeCovAndUcisOutputs(cov_uvm_opts, code_cov.get(), cov_collector.get(),
                                             kernel, json_mode || stats_json);
        !cst.has_value()) {
      PrintCliError(cst.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(cst.error().CliExitCode());
    }
  }

  const auto outcome = ClassifyRun(design, *res);
  if (junit_path.has_value()) {
    const std::string tname =
        in.files.empty() ? std::string("svpp") : in.files.front().stem().string();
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
      fmt::print("{}\n", FormatRunJson(*res, backend_name, outcome, &err));
    } else {
      if (res->assertions_failed > 0 && in.diag_opts.format == svpp::DiagnosticFormat::kHuman) {
        fmt::print(stderr, "sv++: fail: {}\n", outcome.detail);
      }
      PrintCliError(err, in.diag_opts, json_mode || stats_json);
    }
    return static_cast<int>(err.CliExitCode());
  }

  if (stats_json) {
    fmt::print("{}\n", FormatStatsJson(design, *res, backend_name, outcome));
  } else if (json_mode) {
    fmt::print("{}\n", FormatRunJson(*res, backend_name, outcome, nullptr));
  } else {
    fmt::print("{}", res->stdout_text);
    if (!vpi_log.empty()) {
      fmt::print("{}", vpi_log);
    }
    // A checkpointed time slice must concatenate cleanly with its continuation.
    if (res->assertions_failed > 0 || (res->hit_time_limit && !save_ckpt_path)) {
      fmt::print(stderr, "sv++: {}: {}\n", VerdictName(outcome.verdict), outcome.detail);
    }
  }
  if (const int sig = sig_guard.ReceivedSignal(); sig != 0) {
    if (!json_mode && !stats_json) {
      fmt::print(stderr, "sv++: interrupted by signal {} at t={}; outputs flushed cleanly\n", sig,
                 res->end_time);
    }
    return 128 + sig;
  }
  return static_cast<int>(outcome.verdict == RunVerdict::kFail ? svpp::ExitCode::kRuntime
                                                               : svpp::ExitCode::kOk);
}
