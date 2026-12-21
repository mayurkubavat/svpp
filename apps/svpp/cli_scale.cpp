/// @file cli_scale.cpp
/// @brief 3-step separate compilation CLI (`sv++ analyze`, `sv++ elaborate`, `sv++ simulate`)
///        (`apps/svpp`).

#include <fmt/format.h>
#include <yyjson.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "svpp/frontend/separate_compile.hpp"

namespace svpp::cli {

int HandleAnalyzeSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  svpp::frontend::AnalyzeOptions aopts;
  bool json_mode = false;
  bool sim_only = false;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "-work" || arg == "--work") {
      if (i + 1 >= argc) {
        PrintCliError(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                        fmt::format("missing argument for option '{}'", arg)),
                      in.diag_opts, json_mode);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      aopts.work_library = argv[++i];
      continue;
    }
    if (arg == "--lib-dir" || arg == "-lib-dir") {
      if (i + 1 >= argc) {
        PrintCliError(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                        fmt::format("missing argument for option '{}'", arg)),
                      in.diag_opts, json_mode);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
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
    auto need_val = [&]() -> bool {
      if (i + 1 >= argc) {
        PrintCliError(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                        fmt::format("missing argument for option '{}'", arg)),
                      in.diag_opts, json_mode);
        return false;
      }
      return true;
    };
    if (arg == "--lib-dir" || arg == "-lib-dir") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      eopts.lib_root_dir = argv[++i];
      continue;
    }
    if (arg == "--cache-dir" || arg == "-cache-dir") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      eopts.cache_dir = argv[++i];
      continue;
    }
    if (arg == "-o" || arg == "--out" || arg == "--snapshot") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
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
  bool interactive_mode = false;
  TclCliOptions tcl_opts;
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
    auto need_val = [&]() -> bool {
      if (i + 1 >= argc) {
        PrintCliError(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                        fmt::format("missing argument for option '{}'", arg)),
                      in.diag_opts, json_mode || stats_json);
        return false;
      }
      return true;
    };
    if (arg == "--sim-only") {
      sim_only = true;
      continue;
    }
    if (arg == "--seed") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      auto parsed = ParseCliU32(arg, argv[++i]);
      if (!parsed.has_value()) {
        PrintCliError(parsed.error(), in.diag_opts, json_mode || stats_json);
        return static_cast<int>(parsed.error().CliExitCode());
      }
      crv_seed = *parsed;
      continue;
    }
    if (arg == "--solver") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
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
    if (arg == "--backend") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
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
    if (arg == "--threads") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      auto parsed = ParseCliU32(arg, argv[++i]);
      if (!parsed.has_value()) {
        PrintCliError(parsed.error(), in.diag_opts, json_mode || stats_json);
        return static_cast<int>(parsed.error().CliExitCode());
      }
      run_opts.threads = *parsed;
      continue;
    }
    if (arg == "--vcd") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      run_opts.vcd_path = argv[++i];
      continue;
    }
    if (arg == "--fst") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      fst_path = argv[++i];
      continue;
    }
    if (arg == "--save") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      save_ckpt_path = argv[++i];
      continue;
    }
    if (arg == "--restart") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      restart_ckpt_path = argv[++i];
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
    if (arg == "-i" && tcl_opts.ucli_mode) {
      if (!TryConsumeUcliInputShortFlag(argc, argv, i, snapshot_path.has_value(), tcl_opts)) {
        interactive_mode = true;
      }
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
    snapshot_path = (in.cli_cwd.has_value() && std::filesystem::path(arg).is_relative())
                        ? (*in.cli_cwd / arg)
                        : std::filesystem::path(arg);
  }

  if (auto tst = ValidateTclCliOptions(tcl_opts); !tst.has_value()) {
    PrintCliError(tst.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(tst.error().CliExitCode());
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

  const bool tcl_active = tcl_opts.Active() || (tcl_opts.ucli_mode && interactive_mode);
  if (tcl_opts.ucli_mode && interactive_mode) {
    tcl_opts.interactive_tcl = true;
  }

  const bool strict_limit = run_opts.strict_time_limit && !tcl_active;
  if (strict_limit) {
    run_opts.strict_time_limit = false;
  }

  CliSimSession sess;
  CliSimBootstrapOptions bopts;
  bopts.sim_only = sim_only;
  bopts.crv_seed = crv_seed;
  bopts.solver_name = solver_name;
  bopts.restart_ckpt_path = std::move(restart_ckpt_path);
  bopts.fst_path = fst_path;
  bopts.fst_filter = std::move(fst_filter);
  bopts.attach_fst_recorder = true;
  if (auto bst = BootstrapCliSimSession(design, in, run_opts, bopts, sess); !bst.has_value()) {
    PrintCliError(bst.error(), in.diag_opts, json_mode || stats_json);
    return static_cast<int>(bst.error().CliExitCode());
  }

  if (tcl_active) {
    TclSessionContext tcl_ctx;
    tcl_ctx.vcd_path = &run_opts.vcd_path;
    tcl_ctx.fst_path = &fst_path;
    tcl_ctx.save_ckpt_path = &save_ckpt_path;
    tcl_ctx.sig_guard = &sig_guard;
    tcl_ctx.backend_name = backend_name;
    tcl_ctx.json_mode = json_mode;
    tcl_ctx.stats_json = stats_json;
    return RunTclControlSession(design, sess, in, tcl_opts, tcl_ctx);
  }

  std::string vpi_log;
  auto res = RunWithOptionalVpi(design, *sess.kernel, in.vpi_libs, argc, argv, vpi_log);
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
  if (!capped && save_ckpt_path.has_value()) {
    if (auto st = sess.kernel->SaveCheckpoint(*save_ckpt_path); !st.has_value()) {
      PrintCliError(st.error(), in.diag_opts, json_mode || stats_json);
      return static_cast<int>(st.error().CliExitCode());
    }
  }

  const RunOutcome outcome = ClassifyRun(design, *res);
  if (capped) {
    const auto err =
        svpp::Error::Make(svpp::ErrorCode::kTimeLimit,
                          fmt::format("simulation reached --max-time {}", res->end_time));
    if ((json_mode || stats_json) && in.diag_opts.format == svpp::DiagnosticFormat::kHuman) {
      fmt::print("{}\n", FormatRunJson(*res, backend_name, outcome, &err));
    } else {
      PrintCliError(err, in.diag_opts, json_mode || stats_json);
    }
    return static_cast<int>(err.CliExitCode());
  }

  if (json_mode) {
    fmt::print("{}\n", FormatRunJson(*res, backend_name, outcome, nullptr));
  } else if (stats_json) {
    fmt::print("{}\n", FormatStatsJson(design, *res, backend_name, outcome));
  } else {
    if (!res->stdout_text.empty()) {
      fmt::print("{}", res->stdout_text);
    }
    if (!vpi_log.empty()) {
      fmt::print("{}", vpi_log);
    }
  }
  return outcome.verdict == RunVerdict::kPass ? 0 : static_cast<int>(svpp::ExitCode::kRuntime);
}

}  // namespace svpp::cli
