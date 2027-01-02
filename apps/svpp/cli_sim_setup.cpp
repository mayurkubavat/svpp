/// @file cli_sim_setup.cpp
/// @brief Shared simulation kernel, UPF, CRV, FC4SC, code coverage, DPI, SDF, FST, and VPI session
///        bootstrap used across `main.cpp`, `cli_scale.cpp`, `cli_cosim_cocotb.cpp`,
///        `cli_batch_junit.cpp`, and `cli_args.cpp` (`apps/svpp`).
///
/// Architectural invariant:
///   - `CliSimSession` always destroys `vpi` first, clears `kernel->SetPhaseHook(nullptr)`, and
///     destroys `kernel` BEFORE destroying any hooks, recorders, DPI runtime, or leaf engines.

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <iostream>

#include "cli_internal.hpp"
#include "cli_log.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/vpi/vpi.hpp"
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif

namespace svpp::cli {

CliSimSession::~CliSimSession() {
  vpi.reset();
  if (kernel != nullptr) {
    kernel->SetPhaseHook(nullptr);
    kernel.reset();
  }
}

svpp::Status BootstrapCliSimSession(svpp::ir::SimDesign& design, const ParsedInputs& in,
                                    const svpp::sim::RunOptions& run_opts,
                                    const CliSimBootstrapOptions& bopts, CliSimSession& out) {
  svpp::sim::RunOptions eff_run_opts = run_opts;
  if (!eff_run_opts.derived_cache_dir.has_value() && eff_run_opts.derived_cache_store == nullptr) {
    const auto cache_res = svpp::cache::ResolveDefaultCacheDir();
    if (!cache_res.disabled && !cache_res.dir.empty()) {
      std::error_code ec;
      if ((std::filesystem::exists(cache_res.dir, ec) && !ec &&
           std::filesystem::is_directory(cache_res.dir, ec) && !ec) ||
          (std::filesystem::create_directories(cache_res.dir, ec) && !ec)) {
        eff_run_opts.derived_cache_dir = cache_res.dir;
      }
    }
  }
  out.kernel = std::make_unique<svpp::sim::Kernel>(design, eff_run_opts);

  if (bopts.enable_code_cov) {
    out.code_cov = std::make_unique<svpp::sim::CodeCoverageCollector>(design);
    out.kernel->SetCodeCoverageCollector(out.code_cov.get());
  }

  SVPP_ASSIGN_OR_RETURN(out.lp_engine, MakePowerEngineIfConfigured(in));
  if (out.lp_engine != nullptr) {
    out.kernel->SetPowerIntentEngine(out.lp_engine.get());
  }

  if (!bopts.sim_only) {
#ifdef SVPP_HAS_CRAVE
    svpp::crave_adapter::CraveOptions copts;
    copts.seed = bopts.crv_seed;
    copts.backend = svpp::crave_adapter::ParseCraveBackend(bopts.solver_name)
                        .value_or(svpp::crave_adapter::CraveBackend::kZ3);
    out.crv_solver = svpp::crave_adapter::CreateCraveSolver(copts);
    if (out.crv_solver != nullptr) {
      out.kernel->SetConstraintSolver(out.crv_solver.get());
    }
#endif
#ifdef SVPP_HAS_FC4SC
    out.cov_collector = svpp::fc4sc_adapter::CreateFc4scCollector();
    if (out.cov_collector != nullptr) {
      out.kernel->SetCoverageCollector(out.cov_collector.get());
    }
#endif
  }

  const bool has_dpi_imports =
      std::ranges::any_of(design.subprograms, [](const auto& s) { return s.is_dpi_import; });
  if (!in.sv_libs.empty() || has_dpi_imports) {
    for (const auto& root : in.sv_roots) {
      out.dpi.AddSearchRoot(root);
    }
    if (in.cli_cwd.has_value()) {
      out.dpi.AddSearchRoot(*in.cli_cwd);
    }
    if (!in.sv_libs.empty()) {
      // Ensure `vpi_*` C ABI symbols remain exported before loading `-sv_lib` libraries
      // that may invoke VPI routines alongside DPI-C functions.
      svpp::vpi::RetainVpiAbiSymbols();
      SVPP_RETURN_IF_ERROR(out.dpi.PrepareExportStubs(design));
      for (const auto& lib : in.sv_libs) {
        SVPP_RETURN_IF_ERROR(out.dpi.LoadLibrary(lib));
      }
    }
    out.dpi.Attach(design, *out.kernel);
  }

  for (const CliSdfSpec& sdf : in.sdf_specs) {
    svpp::ScopeId target_scope = svpp::ScopeId::Invalid();
    if (!sdf.scope_path.empty()) {
      const auto sc = design.FindScope(sdf.scope_path);
      if (!sc.has_value()) {
        return std::unexpected(
            svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                              fmt::format("unknown SDF target scope '{}'", sdf.scope_path)));
      }
      target_scope = *sc;
    }
    SVPP_RETURN_IF_ERROR(out.kernel->AnnotateSdfFile(sdf.path, target_scope, sdf.corner));
  }

  if (bopts.restart_ckpt_path.has_value()) {
    SVPP_RETURN_IF_ERROR(out.kernel->LoadCheckpoint(*bopts.restart_ckpt_path));
  }

  if (bopts.fst_path.has_value()) {
    svpp::wavedb::FstDumpFilter filter = bopts.fst_filter;
    filter.timescale_exp = static_cast<int8_t>(design.timescale.precision_exp);
    filter.max_array_elems = run_opts.wave_max_array_elems;
    SVPP_RETURN_IF_ERROR(out.fst_writer.Open(*bopts.fst_path, design, filter));
    if (bopts.attach_fst_recorder) {
      out.fst_rec = std::make_unique<svpp::wavedb::FstRecorder>(out.fst_writer, design);
      out.fst_rec->CaptureInitial(out.kernel->State());
      out.kernel->SetPhaseHook(out.fst_rec.get());
    }
  }

  if (bopts.attach_vpi_session && (!in.vpi_libs.empty() || !in.sv_libs.empty())) {
    out.vpi = std::make_unique<svpp::vpi::VpiSession>(design, *out.kernel);
    out.vpi->SetProductVersion(std::string(kSvppVersion));
    out.vpi->SetVlogArgs(run_opts.raw_argv);
    for (const auto& root : in.sv_roots) {
      out.vpi->AddSearchRoot(root);
    }
    if (in.cli_cwd.has_value()) {
      out.vpi->AddSearchRoot(*in.cli_cwd);
    }
    for (const auto& vlib : in.vpi_libs) {
      SVPP_RETURN_IF_ERROR(out.vpi->LoadPlugin(vlib));
    }
  }

  return svpp::OkStatus();
}

svpp::Result<svpp::sim::RunResult> RunWithOptionalVpi(svpp::ir::SimDesign& design,
                                                      svpp::sim::Kernel& kernel,
                                                      const ParsedInputs& in, int argc, char** argv,
                                                      std::string& vpi_log_out) {
  vpi_log_out.clear();
  if (in.vpi_libs.empty() && in.sv_libs.empty()) {
    return kernel.Run();
  }
  std::vector<std::string> vlog_args;
  if (argc > 0 && argv != nullptr) {
    vlog_args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
      vlog_args.emplace_back(argv[i]);
    }
  }
  svpp::vpi::VpiSession vpi(design, kernel);
  vpi.SetProductVersion(std::string(kSvppVersion));
  vpi.SetVlogArgs(std::move(vlog_args));
  for (const auto& root : in.sv_roots) {
    vpi.AddSearchRoot(root);
  }
  if (in.cli_cwd.has_value()) {
    vpi.AddSearchRoot(*in.cli_cwd);
  }
  for (const auto& vlib : in.vpi_libs) {
    SVPP_RETURN_IF_ERROR(vpi.LoadPlugin(vlib));
  }
  auto res = vpi.Run();
  vpi_log_out = vpi.VpiLog();
  return res;
}

int RunCliInteractiveSession(svpp::ir::SimDesign& design, CliSimSession& sess,
                             const ParsedInputs& in, const svpp::sim::RunOptions& run_opts,
                             const std::optional<std::filesystem::path>& fst_path,
                             const std::optional<std::filesystem::path>& save_ckpt_path,
                             bool structured_json) {
  svpp::wavedb::WaveDb interactive_db;
  ApplyWaveDbLimit(in.limits, interactive_db);
  svpp::wavedb::WaveDbRecorder db_rec(interactive_db, design);
  db_rec.CaptureInitial(sess.kernel->State());
  if (fst_path.has_value()) {
    sess.fst_rec = std::make_unique<svpp::wavedb::FstRecorder>(sess.fst_writer, design, &db_rec);
    sess.fst_rec->CaptureInitial(sess.kernel->State());
    sess.kernel->SetPhaseHook(sess.fst_rec.get());
  } else {
    sess.kernel->SetPhaseHook(&db_rec);
  }
  if (sess.vpi == nullptr && (!in.vpi_libs.empty() || !in.sv_libs.empty())) {
    sess.vpi = std::make_unique<svpp::vpi::VpiSession>(design, *sess.kernel);
    sess.vpi->SetProductVersion(std::string(kSvppVersion));
    sess.vpi->SetVlogArgs(run_opts.raw_argv);
    for (const auto& root : in.sv_roots) {
      sess.vpi->AddSearchRoot(root);
    }
    if (in.cli_cwd.has_value()) {
      sess.vpi->AddSearchRoot(*in.cli_cwd);
    }
    for (const auto& vlib : in.vpi_libs) {
      if (auto vst = sess.vpi->LoadPlugin(vlib); !vst.has_value()) {
        sess.vpi.reset();
        sess.kernel->SetPhaseHook(nullptr);
        sess.fst_rec.reset();
        PrintCliError(vst.error(), in.diag_opts, structured_json);
        return static_cast<int>(vst.error().CliExitCode());
      }
    }
  }
  CliTeeOStream tee_out(&std::cout, /*tee_to_log=*/true);
  const int rc = RunInteractiveConsole(design, *sess.kernel, interactive_db, std::cin, tee_out);
  if (sess.vpi != nullptr) {
    if (!sess.vpi->VpiLog().empty()) {
      CliPrintStdout(sess.vpi->VpiLog());
    }
    sess.vpi.reset();
  }
  // Detach PhaseHook and destroy FstRecorder before local `db_rec` / `interactive_db` exit scope.
  sess.kernel->SetPhaseHook(nullptr);
  sess.fst_rec.reset();
  if (fst_path.has_value()) {
    if (auto fst_st = sess.fst_writer.Close(); !fst_st.has_value()) {
      PrintCliError(fst_st.error(), in.diag_opts, structured_json);
      return static_cast<int>(fst_st.error().CliExitCode());
    }
  }
  if (save_ckpt_path.has_value()) {
    if (auto st = sess.kernel->SaveCheckpoint(*save_ckpt_path); !st.has_value()) {
      PrintCliError(st.error(), in.diag_opts, structured_json);
      return static_cast<int>(st.error().CliExitCode());
    }
  }
  return rc;
}

void MaybeEmitIrMemoryStats(const svpp::ir::SimDesign& design) {
  const char* env_mem = std::getenv("SVPP_IR_MEM_STATS");
  if (env_mem == nullptr || *env_mem == '\0') {
    return;
  }
  std::string lower(env_mem);
  std::ranges::transform(lower, lower.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (lower != "1" && lower != "true" && lower != "yes" && lower != "on") {
    return;
  }
  const svpp::ir::IrMemoryStats m = design.ComputeIrMemoryStats();
  CliPrintStderr(fmt::format(
      "[sv++ ir-mem] total_bytes={} signals_bytes={} arrays_bytes={} scopes_bytes={} "
      "processes_bytes={} process_templates_bytes={} expr_nodes_bytes={} stmt_nodes_bytes={} "
      "subprograms_bytes={} struct_fields_bytes={} paths_bytes={} other_bytes={} "
      "expr_nodes={} stmt_nodes={} unique_struct_layouts={} unique_process_templates={} "
      "templated_processes={} signal_path_bytes={} array_path_bytes={} alias_path_bytes={} "
      "scope_path_bytes={}\n",
      m.total_bytes, m.signals_bytes, m.arrays_bytes, m.scopes_bytes, m.processes_bytes,
      m.process_templates_bytes, m.expr_nodes_bytes, m.stmt_nodes_bytes, m.subprograms_bytes,
      m.struct_fields_bytes, m.paths_bytes, m.other_bytes, m.expr_nodes_count, m.stmt_nodes_count,
      m.unique_struct_layouts, m.unique_process_templates, m.templated_processes,
      m.signal_full_path_bytes, m.array_full_path_bytes, m.alias_full_path_bytes,
      m.scope_full_path_bytes));
}

svpp::frontend::CompileResult CompileFilesWithProgress(const ParsedInputs& in,
                                                       bool structured_output) {
  bool env_enabled = false;
  if (const char* env_prog = std::getenv("SVPP_COMPILE_PROGRESS");
      env_prog != nullptr && *env_prog != '\0') {
    std::string lower(env_prog);
    std::ranges::transform(lower, lower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    env_enabled = (lower != "0" && lower != "false" && lower != "off" && lower != "no");
  }
  const bool emit_progress = (in.compile_only || env_enabled) && !in.quiet_mode &&
                             !structured_output &&
                             in.diag_opts.format == svpp::DiagnosticFormat::kHuman;
  const auto t0 = std::chrono::steady_clock::now();
  if (emit_progress) {
    CliPrintStderr(fmt::format("[sv++ compile] stage=compile files={}\n", in.files.size()));
  }
  svpp::frontend::CompileResult comp =
      svpp::frontend::CompileFilesWithDiagnostics(in.files, in.comp_opts);
  if (emit_progress) {
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    if (comp.design.has_value() && !comp.diagnostics.HasErrors()) {
      CliPrintStderr(fmt::format(
          "[sv++ compile] stage=done scopes={} signals={} arrays={} processes={} wall_ms={}\n",
          comp.design->scopes.size(), comp.design->signals.size(), comp.design->arrays.size(),
          comp.design->processes.size(), elapsed_ms));
    } else {
      CliPrintStderr(fmt::format("[sv++ compile] stage=failed errors={} wall_ms={}\n",
                                 comp.diagnostics.ErrorCount(), elapsed_ms));
    }
  }
  if (comp.design.has_value() && !comp.diagnostics.HasErrors()) {
    MaybeEmitIrMemoryStats(*comp.design);
  }
  return comp;
}

}  // namespace svpp::cli
