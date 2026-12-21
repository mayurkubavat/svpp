/// @file cli_sim_setup.cpp
/// @brief Shared simulation kernel, UPF, CRV, FC4SC, code coverage, DPI, FST, and VPI session
///        bootstrap used across `main.cpp`, `cli_scale.cpp`, `cli_cosim_cocotb.cpp`,
///        `cli_batch_junit.cpp`, and `cli_args.cpp` (`apps/svpp`).
///
/// Architectural invariant:
///   - `CliSimSession` always clears `kernel->SetPhaseHook(nullptr)` and destroys `kernel`
///     BEFORE destroying any hooks, recorders, DPI runtime, or leaf engines.

#include "cli_internal.hpp"
#include "svpp/vpi/vpi.hpp"
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif

namespace svpp::cli {

CliSimSession::~CliSimSession() {
  if (kernel != nullptr) {
    kernel->SetPhaseHook(nullptr);
    kernel.reset();
  }
}

svpp::Status BootstrapCliSimSession(svpp::ir::SimDesign& design, const ParsedInputs& in,
                                    const svpp::sim::RunOptions& run_opts,
                                    const CliSimBootstrapOptions& bopts, CliSimSession& out) {
  out.kernel = std::make_unique<svpp::sim::Kernel>(design, run_opts);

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

  if (!in.sv_libs.empty()) {
    for (const auto& lib : in.sv_libs) {
      SVPP_RETURN_IF_ERROR(out.dpi.LoadLibrary(lib));
    }
    out.dpi.Attach(design, *out.kernel);
  }

  if (bopts.restart_ckpt_path.has_value()) {
    SVPP_RETURN_IF_ERROR(out.kernel->LoadCheckpoint(*bopts.restart_ckpt_path));
  }

  if (bopts.fst_path.has_value()) {
    svpp::wavedb::FstDumpFilter filter = bopts.fst_filter;
    filter.timescale_exp = static_cast<int8_t>(design.timescale.precision_exp);
    SVPP_RETURN_IF_ERROR(out.fst_writer.Open(*bopts.fst_path, design, filter));
    if (bopts.attach_fst_recorder) {
      out.fst_rec = std::make_unique<svpp::wavedb::FstRecorder>(out.fst_writer, design);
      out.fst_rec->CaptureInitial(out.kernel->State());
      out.kernel->SetPhaseHook(out.fst_rec.get());
    }
  }

  return svpp::OkStatus();
}

svpp::Result<svpp::sim::RunResult> RunWithOptionalVpi(
    svpp::ir::SimDesign& design, svpp::sim::Kernel& kernel,
    const std::vector<std::filesystem::path>& vpi_libs, int argc, char** argv,
    std::string& vpi_log_out) {
  vpi_log_out.clear();
  if (vpi_libs.empty()) {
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
  for (const auto& vlib : vpi_libs) {
    SVPP_RETURN_IF_ERROR(vpi.LoadPlugin(vlib));
  }
  auto res = vpi.Run();
  vpi_log_out = vpi.VpiLog();
  return res;
}

}  // namespace svpp::cli
