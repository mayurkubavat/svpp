// =============================================================================
// apps/svpp/cli_scale.cpp — 3-Step Separate Compilation CLI (`analyze`/`elaborate`/`simulate`)
// =============================================================================

#include <fmt/format.h>
#include <yyjson.h>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "svpp/dpi/dpi.hpp"
#include "svpp/frontend/separate_compile.hpp"
#include "svpp/vpi/vpi.hpp"
#include "svpp/wavedb/fst.hpp"
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif

namespace svpp::cli {

int HandleAnalyzeSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  svpp::frontend::AnalyzeOptions aopts;
  bool json_mode = false;
  bool sim_only = false;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if ((arg == "-work" || arg == "--work") && i + 1 < argc) {
      aopts.work_library = argv[++i];
      continue;
    }
    if ((arg == "--lib-dir" || arg == "-lib-dir") && i + 1 < argc) {
      aopts.lib_root_dir = argv[++i];
      continue;
    }
    if (arg == "--json") {
      json_mode = true;
      continue;
    }
    if (arg == "--sim-only") {
      sim_only = true;
      continue;
    }
    svpp::Status st = svpp::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        PrintCliError(st.error(), in.diag_opts, json_mode);
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    if (!arg.empty() && arg[0] == '-') {
      const auto err =
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("unknown option '{}' for 'sv++ analyze'", arg));
      PrintCliError(err, in.diag_opts, json_mode);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    in.files.emplace_back(in.cli_cwd.has_value() && std::filesystem::path(arg).is_relative()
                              ? (*in.cli_cwd / arg)
                              : std::filesystem::path(arg));
  }

  if (in.files.empty()) {
    fmt::print(stderr,
               "usage: sv++ analyze [-work <lib>] [--lib-dir <dir>] [options] <file.sv>...\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  if (!sim_only) {
#ifdef SVPP_HAS_CRAVE
    in.comp_opts.features.enable_crv = true;
#endif
#ifdef SVPP_HAS_FC4SC
    in.comp_opts.features.enable_coverage = true;
#endif
  }
  aopts.compile_opts = in.comp_opts;

  auto res = svpp::frontend::AnalyzeToLibrary(in.files, aopts);
  if (!res.has_value()) {
    PrintCliError(res.error(), in.diag_opts, json_mode);
    return static_cast<int>(res.error().CliExitCode());
  }

  if (json_mode) {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "schema", "svpp.analyze/1");
    yyjson_mut_obj_add_str(doc, root, "status", "ok");
    yyjson_mut_obj_add_strcpy(doc, root, "library", res->library_name.c_str());
    yyjson_mut_obj_add_strcpy(doc, root, "manifest", res->library_manifest_path.string().c_str());
    yyjson_mut_val* uarr = yyjson_mut_arr(doc);
    for (const auto& u : res->analyzed_units) {
      yyjson_mut_val* uo = yyjson_mut_obj(doc);
      const auto k = svpp::frontend::DesignUnitKindName(u.kind);
      yyjson_mut_obj_add_strncpy(doc, uo, "kind", k.data(), k.size());
      yyjson_mut_obj_add_strcpy(doc, uo, "name", u.name.c_str());
      yyjson_mut_obj_add_uint(doc, uo, "source_hash", u.source_hash);
      yyjson_mut_arr_append(uarr, uo);
    }
    yyjson_mut_obj_add_val(doc, root, "units", uarr);
    fmt::print("{}\n", WriteMut(doc));
  }
  return 0;
}

int HandleElaborateSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  svpp::frontend::ElaborateSnapshotOptions eopts;
  bool json_mode = false;
  bool sim_only = false;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if ((arg == "--lib-dir" || arg == "-lib-dir") && i + 1 < argc) {
      eopts.lib_root_dir = argv[++i];
      continue;
    }
    if ((arg == "--cache-dir" || arg == "-cache-dir") && i + 1 < argc) {
      eopts.cache_dir = argv[++i];
      continue;
    }
    if ((arg == "-o" || arg == "--out" || arg == "--snapshot") && i + 1 < argc) {
      eopts.snapshot_out = argv[++i];
      continue;
    }
    if (arg == "--json") {
      json_mode = true;
      continue;
    }
    if (arg == "--sim-only") {
      sim_only = true;
      continue;
    }
    svpp::Status st = svpp::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        PrintCliError(st.error(), in.diag_opts, json_mode);
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    if (!arg.empty() && arg[0] == '-') {
      const auto err =
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("unknown option '{}' for 'sv++ elaborate'", arg));
      PrintCliError(err, in.diag_opts, json_mode);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
  }

  if (!in.comp_opts.top_module.has_value() && !in.comp_opts.config_name.has_value()) {
    fmt::print(stderr,
               "usage: sv++ elaborate -top <top> [-L <lib>...] [--lib-dir <dir>] "
               "[--cache-dir <dir>] -o <snapshot>\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  if (!sim_only) {
#ifdef SVPP_HAS_CRAVE
    in.comp_opts.features.enable_crv = true;
#endif
#ifdef SVPP_HAS_FC4SC
    in.comp_opts.features.enable_coverage = true;
#endif
  }

  eopts.top_module = in.comp_opts.top_module;
  eopts.config_name = in.comp_opts.config_name;
  eopts.library_search_order = in.comp_opts.lib_search_order;
  eopts.compile_opts = in.comp_opts;

  auto snap = svpp::frontend::ElaborateFromLibraries(eopts);
  if (!snap.has_value()) {
    PrintCliError(snap.error(), in.diag_opts, json_mode);
    return static_cast<int>(snap.error().CliExitCode());
  }

  if (json_mode) {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "schema", "svpp.elaborate/1");
    yyjson_mut_obj_add_str(doc, root, "status", "ok");
    yyjson_mut_obj_add_strcpy(doc, root, "top_module", snap->top_module.c_str());
    yyjson_mut_obj_add_uint(doc, root, "design_hash", snap->design_hash);
    yyjson_mut_obj_add_uint(doc, root, "total_partitions", snap->cache_stats.total_partitions);
    yyjson_mut_obj_add_uint(doc, root, "cache_hits", snap->cache_stats.cache_hits);
    yyjson_mut_obj_add_uint(doc, root, "cache_misses", snap->cache_stats.cache_misses);
    yyjson_mut_obj_add_uint(doc, root, "elab_wall_us", snap->cache_stats.elab_wall_us);
    if (!snap->snapshot_path.empty()) {
      yyjson_mut_obj_add_strcpy(doc, root, "snapshot", snap->snapshot_path.string().c_str());
    }
    fmt::print("{}\n", WriteMut(doc));
  }
  return 0;
}

int HandleSimulateSubcommand(int argc, char** argv) {
  ParsedInputs in;
  svpp::sim::RunOptions run_opts;
  bool json_mode = false;
  bool stats_json = false;
  bool sim_only = false;
  uint32_t crv_seed = 1;
  std::string solver_name = "z3";
  std::string backend_name = "scalar";
  std::optional<std::filesystem::path> snapshot_path;
  std::optional<std::filesystem::path> save_ckpt_path;
  std::optional<std::filesystem::path> restart_ckpt_path;
  std::optional<std::filesystem::path> fst_path;
  svpp::wavedb::FstDumpFilter fst_filter;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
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
    if (arg == "--save" && i + 1 < argc) {
      save_ckpt_path = argv[++i];
      continue;
    }
    if (arg == "--restart" && i + 1 < argc) {
      restart_ckpt_path = argv[++i];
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
      const auto err =
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("unknown option '{}' for 'sv++ simulate'", arg));
      PrintCliError(err, in.diag_opts, json_mode || stats_json);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    snapshot_path = std::filesystem::path(arg);
  }

  if (!snapshot_path.has_value()) {
    fmt::print(stderr, "usage: sv++ simulate <snapshot> [simulation options]\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }

  auto snap = svpp::frontend::LoadElaboratedSnapshot(*snapshot_path);
  if (!snap.has_value()) {
    PrintCliError(snap.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(snap.error().CliExitCode());
  }
  svpp::ir::SimDesign& design = snap->design;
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

  svpp::sim::Kernel kernel(design, run_opts);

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
    (void)solver_name;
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
    fst_rec = std::make_unique<svpp::wavedb::FstRecorder>(fst_writer, design);
    fst_rec->CaptureInitial(kernel.State());
    kernel.SetPhaseHook(fst_rec.get());
  }

  auto res = kernel.Run();
  if (fst_path.has_value()) {
    const auto fst_close_st = fst_writer.Close();
    (void)fst_close_st;
  }
  if (!res.has_value()) {
    PrintCliError(res.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(res.error().CliExitCode());
  }
  if (save_ckpt_path.has_value()) {
    if (auto st = kernel.SaveCheckpoint(*save_ckpt_path); !st.has_value()) {
      PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(st.error().CliExitCode());
    }
  }

  const RunOutcome outcome = ClassifyRun(design, *res);
  if (json_mode) {
    fmt::print("{}\n", FormatRunJson(*res, backend_name, outcome, nullptr));
  } else if (stats_json) {
    fmt::print("{}\n", FormatStatsJson(design, *res, backend_name, outcome));
  } else if (!res->stdout_text.empty()) {
    fmt::print("{}", res->stdout_text);
  }
  return outcome.verdict == RunVerdict::kPass ? 0 : static_cast<int>(svpp::ExitCode::kRuntime);
}

}  // namespace svpp::cli
