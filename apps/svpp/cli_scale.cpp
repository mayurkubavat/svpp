/// @file cli_scale.cpp
/// @brief 3-step separate compilation CLI (`sv++ analyze`, `sv++ elaborate`, `sv++ simulate`)
///        (`apps/svpp`).

#include <fmt/format.h>
#include <yyjson.h>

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
#include "cli_ir_cache.hpp"
#include "cli_log.hpp"
#include "cli_msie.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/frontend/separate_compile.hpp"

namespace svpp::cli {

int HandleAnalyzeSubcommand(int argc, char** argv) {
  ParsedInputs in;
  CovUvmCliOptions cov_uvm_opts;
  std::optional<uint64_t> max_time;
  svpp::frontend::AnalyzeOptions aopts;
  bool explicit_work = false;
  bool json_mode = false;
  bool stats_json_unused = false;
  bool sim_only = false;
  bool end_of_options = false;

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
            "usage: sv++ analyze [-work <lib>] [--lib-dir <dir>] [options] <file.sv>...\n"
            "  Step 1 of 3-step flow: preprocess, parse, and store design units in a logical "
            "library.\n"
            "  Supports -work <lib>, --lib-dir <dir>, -uvm, -uvm-2020, -uvmhome, -I, -D, -f, -F, "
            "-C, --json.\n");
        return 0;
      }
      std::string_view val;
      svpp::Status opt_err = svpp::OkStatus();
      if (MatchCliFlagValue(argc, argv, i, {"-work", "--work"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        aopts.work_library = std::string(val);
        explicit_work = true;
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--lib-dir", "-lib-dir"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        aopts.lib_root_dir = ResolveCliPath(in.cli_cwd, val);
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
      svpp::Status cov_st = svpp::OkStatus();
      if (TryConsumeCovUvmOption(argc, argv, i, cov_uvm_opts, cov_st)) {
        if (!cov_st.has_value()) {
          PrintCliError(cov_st.error(), in.diag_opts, json_mode);
          return static_cast<int>(cov_st.error().CliExitCode());
        }
        continue;
      }
      svpp::Status st = svpp::OkStatus();
      if (TryConsumeCommonOption(argc, argv, i, in, max_time, st,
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
                              fmt::format("unknown option '{}' for 'sv++ analyze'", arg));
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

  if (in.diag_opts.list_diagnostics) {
    PrintDiagnosticCatalog(in.diag_opts, json_mode);
    return static_cast<int>(svpp::ExitCode::kOk);
  }
  SyncParsedInputsToCovUvm(in, cov_uvm_opts);
  if (auto ust = PrepareUvmCompileInputs(argv[0], cov_uvm_opts, in.comp_opts, in.files, sim_only);
      !ust.has_value()) {
    PrintCliError(ust.error(), in.diag_opts, json_mode);
    return static_cast<int>(ust.error().CliExitCode());
  }
  if (in.files.empty()) {
    CliPrintStderr("usage: sv++ analyze [-work <lib>] [--lib-dir <dir>] [options] <file.sv>...\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  aopts.lib_root_dir = ResolveCliPath(in.cli_cwd, aopts.lib_root_dir.string());
  if (auto setup = DiscoverLibrarySetup(in.cli_cwd, in.setup_path); !setup.has_value()) {
    PrintCliError(setup.error(), in.diag_opts, json_mode);
    return static_cast<int>(setup.error().CliExitCode());
  } else if (setup->has_value()) {
    aopts.library_paths = (*setup)->library_paths;
    if (!explicit_work && (*setup)->work_library.has_value()) {
      aopts.work_library = *(*setup)->work_library;
    }
  }

  if (!sim_only) {
#ifdef SVPP_HAS_CRAVE
    in.comp_opts.features.enable_crv = true;
#endif
#ifdef SVPP_HAS_FC4SC
    in.comp_opts.features.enable_coverage = true;
#endif
  }
  ConfigureDefaultUnitCacheDir(in.comp_opts);
  aopts.compile_opts = in.comp_opts;

  auto res = svpp::frontend::AnalyzeToLibrary(in.files, aopts);
  if (!res.has_value()) {
    PrintCliError(res.error(), in.diag_opts, json_mode);
    return static_cast<int>(res.error().CliExitCode());
  }
  if (!res->diagnostics.Empty()) {
    PrintDiagnostics(res->diagnostics, res->sources.get(), in.diag_opts, false, false);
  }
  PrintWaiverReportIfRequested(res->diagnostics, in.diag_opts);

  if (json_mode) {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "schema", "svpp.analyze/1");
    yyjson_mut_obj_add_str(doc, root, "status", "ok");
    yyjson_mut_obj_add_strcpy(doc, root, "library", res->library_name.c_str());
    yyjson_mut_obj_add_strcpy(doc, root, "manifest", res->library_manifest_path.string().c_str());
    yyjson_mut_obj_add_uint(doc, root, "unchanged_units", res->unchanged_units);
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
    CliPrintStdout(WriteMut(doc) + "\n");
  }
  return 0;
}

int HandleElaborateSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  svpp::frontend::ElaborateSnapshotOptions eopts;
  MsieElaborateOptions msie_opts;
  CovUvmCliOptions cov_uvm_opts;
  std::optional<std::filesystem::path> emit_native_dir;
  bool json_mode = false;
  bool stats_json_unused = false;
  bool sim_only = false;
  bool end_of_options = false;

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
            "usage: sv++ elaborate [-top] <top>... [-L <lib>...] [--lib-dir <dir>] "
            "[--cache-dir <dir>] [-o <snapshot>]\n"
            "  Step 2 of 3-step flow: resolve logical libraries and write a .svppsnap snapshot.\n"
            "  Supports repeated -top/--top or positional tops, --config, -L, -G, -timescale,\n"
            "  -override_timescale, --no-ir-partitions, --jobs <N>, --dpi-export-stub-out <path>,\n"
            "  --json, --primary-top <mod>, --primary <path_or_key>, --href <file>, "
            "--gen-href <file>.\n");
        return 0;
      }
      std::string_view val;
      svpp::Status opt_err = svpp::OkStatus();
      if (MatchCliFlagValue(argc, argv, i, {"--lib-dir", "-lib-dir"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        eopts.lib_root_dir = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--cache-dir", "-cache-dir"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        eopts.cache_dir = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"-o", "--out", "--snapshot"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        eopts.snapshot_out = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--emit-native"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        emit_native_dir = ResolveCliPath(in.cli_cwd, val);
        continue;
      }
      if (TryConsumeMsieElaborateOption(argc, argv, i, in, msie_opts, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        continue;
      }
      if (arg == "--no-ir-partitions") {
        eopts.enable_ir_partitions = false;
        continue;
      }
      if (MatchCliFlagValue(argc, argv, i, {"--jobs", "-jobs"}, val, opt_err)) {
        if (!opt_err.has_value()) {
          PrintCliError(opt_err.error(), in.diag_opts, json_mode);
          return static_cast<int>(opt_err.error().CliExitCode());
        }
        uint64_t parsed_jobs = 0u;
        bool jobs_ok = !val.empty();
        for (char c : val) {
          if (c < '0' || c > '9') {
            jobs_ok = false;
            break;
          }
          parsed_jobs = parsed_jobs * 10u + static_cast<uint64_t>(c - '0');
          if (parsed_jobs > 1024u) {
            jobs_ok = false;
            break;
          }
        }
        if (!jobs_ok) {
          const auto err = svpp::Error::Make(
              svpp::ErrorCode::kInvalidOption,
              fmt::format("invalid --jobs value '{}' (expected 0..1024)", val));
          PrintCliError(err, in.diag_opts, json_mode);
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
        eopts.max_partition_jobs = static_cast<uint32_t>(parsed_jobs);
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
      svpp::Status cov_st = svpp::OkStatus();
      if (TryConsumeCovUvmOption(argc, argv, i, cov_uvm_opts, cov_st)) {
        if (!cov_st.has_value()) {
          PrintCliError(cov_st.error(), in.diag_opts, json_mode);
          return static_cast<int>(cov_st.error().CliExitCode());
        }
        continue;
      }
      svpp::Status st = svpp::OkStatus();
      if (TryConsumeCommonOption(argc, argv, i, in, max_time, st,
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
                              fmt::format("unknown option '{}' for 'sv++ elaborate'", arg));
        PrintCliError(err, in.diag_opts, json_mode);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
    }
    svpp::Status c_err = svpp::OkStatus();
    if (TryConsumeExistingCSourceArg(arg, in.cli_cwd, in.c_sources, c_err)) {
      if (!c_err.has_value()) {
        PrintCliError(c_err.error(), in.diag_opts, json_mode);
        return static_cast<int>(c_err.error().CliExitCode());
      }
      continue;
    }
    if (msie_opts.gen_href_path.has_value()) {
      const std::filesystem::path cand = ResolveCliPath(in.cli_cwd, arg);
      const std::string ext = svpp::base::ToLowerAscii(cand.extension().string());
      std::error_code ec;
      if ((ext == ".sv" || ext == ".v" || ext == ".svh" || ext == ".vh") &&
          std::filesystem::is_regular_file(cand, ec) && !ec) {
        in.files.push_back(cand);
        continue;
      }
    }
    AddTopModule(in.comp_opts, arg);
  }

  CliLogTee log_tee;
  if (in.log_path.has_value()) {
    if (auto lst = log_tee.Open(ResolveCliPath(in.cli_cwd, in.log_path->string()));
        !lst.has_value()) {
      PrintCliError(lst.error(), in.diag_opts, json_mode);
      return static_cast<int>(lst.error().CliExitCode());
    }
  }

  if (in.diag_opts.list_diagnostics) {
    PrintDiagnosticCatalog(in.diag_opts, json_mode);
    return static_cast<int>(svpp::ExitCode::kOk);
  }
  if (auto mst = ValidateMsieElaborateOptions(msie_opts); !mst.has_value()) {
    PrintCliError(mst.error(), in.diag_opts, json_mode);
    return static_cast<int>(mst.error().CliExitCode());
  }
  if (!in.comp_opts.top_module.has_value() && in.comp_opts.top_modules.empty() &&
      !in.comp_opts.config_name.has_value() && !msie_opts.primary_top.has_value()) {
    CliPrintStderr(
        "usage: sv++ elaborate [-top] <top>... [-L <lib>...] [--lib-dir <dir>] "
        "[--cache-dir <dir>] -o <snapshot>\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  eopts.lib_root_dir = ResolveCliPath(in.cli_cwd, eopts.lib_root_dir.string());
  if (eopts.cache_dir.has_value()) {
    eopts.cache_dir = ResolveCliPath(in.cli_cwd, eopts.cache_dir->string());
  }
  if (eopts.snapshot_out.has_value()) {
    eopts.snapshot_out = ResolveCliPath(in.cli_cwd, eopts.snapshot_out->string());
  }
  if (msie_opts.href_path.has_value()) {
    msie_opts.href_path = ResolveCliPath(in.cli_cwd, msie_opts.href_path->string());
  }
  if (msie_opts.gen_href_path.has_value()) {
    msie_opts.gen_href_path = ResolveCliPath(in.cli_cwd, msie_opts.gen_href_path->string());
  }

  SyncParsedInputsToCovUvm(in, cov_uvm_opts);
  if (!sim_only) {
#ifdef SVPP_HAS_CRAVE
    in.comp_opts.features.enable_crv = true;
#endif
#ifdef SVPP_HAS_FC4SC
    in.comp_opts.features.enable_coverage = true;
#endif
    if (cov_uvm_opts.enable_uvm || cov_uvm_opts.uvm_home.has_value()) {
      in.comp_opts.features.enable_crv = true;
    }
  }

  if (auto setup = DiscoverLibrarySetup(in.cli_cwd, in.setup_path); !setup.has_value()) {
    PrintCliError(setup.error(), in.diag_opts, json_mode);
    return static_cast<int>(setup.error().CliExitCode());
  } else if (setup->has_value()) {
    eopts.library_paths = (*setup)->library_paths;
    if (in.comp_opts.lib_search_order.empty() && (*setup)->work_library.has_value()) {
      in.comp_opts.lib_search_order.push_back(*(*setup)->work_library);
    }
  }
  if (!in.c_sources.empty()) {
    const auto bdir = in.build_dir.value_or(
        eopts.snapshot_out.has_value() ? eopts.snapshot_out->parent_path() : eopts.lib_root_dir);
    auto dpi_lib = CompileUserDpiSources(in.c_sources, in.c_flags, in.ld_flags, bdir, argv[0]);
    if (!dpi_lib.has_value()) {
      PrintCliError(dpi_lib.error(), in.diag_opts, json_mode);
      return static_cast<int>(dpi_lib.error().CliExitCode());
    }
    in.sv_libs.push_back(std::move(*dpi_lib));
  }
  PopulateSnapshotRuntimeDefaults(in, cov_uvm_opts, eopts.runtime_defaults);

  const std::optional<std::filesystem::path> requested_snap_out = eopts.snapshot_out;
  eopts.snapshot_out.reset();
  eopts.top_module = in.comp_opts.top_module;
  eopts.top_modules = in.comp_opts.top_modules;
  eopts.config_name = in.comp_opts.config_name;
  eopts.library_search_order = in.comp_opts.lib_search_order;
  ConfigureDefaultUnitCacheDir(in.comp_opts);
  eopts.compile_opts = in.comp_opts;

  if (msie_opts.Active()) {
    return RunMsieElaborateFlow(in, eopts, msie_opts, requested_snap_out, emit_native_dir,
                                json_mode);
  }

  svpp::DiagnosticBag elab_diags;
  std::shared_ptr<svpp::lang::SourceManager> elab_sources;
  eopts.diagnostics_out = &elab_diags;
  eopts.sources_out = &elab_sources;

  auto snap = svpp::frontend::ElaborateFromLibraries(eopts);
  if (!snap.has_value()) {
    if (elab_diags.HasErrors()) {
      PrintDiagnostics(elab_diags, elab_sources.get(), in.diag_opts, json_mode, true);
      PrintWaiverReportIfRequested(elab_diags, in.diag_opts);
      return static_cast<int>(elab_diags.DetermineExitCode());
    }
    if (!elab_diags.Empty()) {
      PrintDiagnostics(elab_diags, elab_sources.get(), in.diag_opts, false, false);
    }
    PrintWaiverReportIfRequested(elab_diags, in.diag_opts);
    PrintCliError(snap.error(), in.diag_opts, json_mode);
    return static_cast<int>(snap.error().CliExitCode());
  }
  if (!snap->diagnostics.Empty()) {
    PrintDiagnostics(snap->diagnostics, snap->sources.get(), in.diag_opts, false, false);
  }
  PrintWaiverReportIfRequested(snap->diagnostics, in.diag_opts);
  if (auto dst = EmitDpiExportStubIfRequested(in, snap->design); !dst.has_value()) {
    PrintCliError(dst.error(), in.diag_opts, json_mode);
    return static_cast<int>(dst.error().CliExitCode());
  }
  bool wrote_binary_cache = false;
  if (requested_snap_out.has_value()) {
    snap->snapshot_path = *requested_snap_out;
    if (auto sst = SaveSnapshotWithBinaryCache(*snap, *requested_snap_out, &wrote_binary_cache);
        !sst.has_value()) {
      PrintCliError(sst.error(), in.diag_opts, json_mode);
      return static_cast<int>(sst.error().CliExitCode());
    }
  }
  std::optional<std::filesystem::path> native_lib_out;
  if (emit_native_dir.has_value()) {
    auto nres = EmitNativeCompiledModel(snap->design, *emit_native_dir);
    if (!nres.has_value()) {
      PrintCliError(nres.error(), in.diag_opts, json_mode);
      return static_cast<int>(nres.error().CliExitCode());
    }
    native_lib_out = std::move(*nres);
  }

  if (json_mode) {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "schema", "svpp.elaborate/1");
    yyjson_mut_obj_add_str(doc, root, "status", "ok");
    yyjson_mut_obj_add_strcpy(doc, root, "top_module", snap->top_module.c_str());
    yyjson_mut_val* tarr = yyjson_mut_arr(doc);
    for (const std::string& tm : snap->top_modules) {
      yyjson_mut_arr_add_strcpy(doc, tarr, tm.c_str());
    }
    yyjson_mut_obj_add_val(doc, root, "top_modules", tarr);
    yyjson_mut_obj_add_uint(doc, root, "design_hash", snap->design_hash);
    yyjson_mut_obj_add_uint(doc, root, "total_partitions", snap->cache_stats.total_partitions);
    yyjson_mut_obj_add_uint(doc, root, "cache_hits", snap->cache_stats.cache_hits);
    yyjson_mut_obj_add_uint(doc, root, "cache_misses", snap->cache_stats.cache_misses);
    yyjson_mut_obj_add_uint(doc, root, "sema_cache_hits", snap->cache_stats.sema_cache_hits);
    yyjson_mut_obj_add_uint(doc, root, "ir_partition_hits", snap->cache_stats.ir_partition_hits);
    yyjson_mut_obj_add_uint(doc, root, "ir_partition_misses",
                            snap->cache_stats.ir_partition_misses);
    yyjson_mut_obj_add_uint(doc, root, "ir_partition_fallbacks",
                            snap->cache_stats.ir_partition_fallbacks);
    yyjson_mut_obj_add_uint(doc, root, "ir_partition_mounted_instances",
                            snap->cache_stats.ir_partition_mounted_instances);
    yyjson_mut_obj_add_uint(doc, root, "ir_partition_link_us",
                            snap->cache_stats.ir_partition_link_us);
    yyjson_mut_obj_add_bool(doc, root, "binary_cache", wrote_binary_cache);
    yyjson_mut_obj_add_uint(doc, root, "elab_wall_us", snap->cache_stats.elab_wall_us);
    if (!snap->snapshot_path.empty()) {
      yyjson_mut_obj_add_strcpy(doc, root, "snapshot", snap->snapshot_path.string().c_str());
    }
    if (native_lib_out.has_value()) {
      yyjson_mut_obj_add_strcpy(doc, root, "native_lib", native_lib_out->string().c_str());
    }
    CliPrintStdout(WriteMut(doc) + "\n");
  }
  return 0;
}

}  // namespace svpp::cli
