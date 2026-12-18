// =============================================================================
// tests/crv_cov/svpp_crv_stability_helpers.hpp — Shared Helpers for CRV CRV Suite
// =============================================================================

#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/crave/crave_solver.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace svpp::crv_test {

inline frontend::CompileOptions CrvOpts() {
  frontend::CompileOptions opts;
  opts.features.enable_crv = true;
  opts.features.enable_coverage = false;
  return opts;
}

inline uint64_t ReadSig(const ir::SimDesign& design, const sim::Kernel& kernel,
                        std::string_view name) {
  const auto sid = design.FindSignal(std::string("top.") + std::string(name));
  EXPECT_TRUE(sid.has_value()) << name;
  return sid.has_value() ? kernel.State().ReadEffective(*sid)->ToU64().value_or(0) : 0;
}

struct SimCheckResult {
  uint64_t s0_ok = 0;
  uint64_t s1_ok = 0;
  uint64_t s2_ok = 0;
  uint64_t s3_ok = 0;
  uint64_t digest = 0;
  std::string stdout_text;
  std::vector<sim::SolveOutcome> unsat_history;
};

inline SimCheckResult RunMatrixSv(std::string_view filename, const std::string& sv, uint32_t seed,
                                  sim::BackendKind backend = sim::BackendKind::kCpuScalar,
                                  uint32_t threads = 1u) {
  SimCheckResult out;
  auto design = frontend::CompileString(std::string(filename), sv, CrvOpts());
  if (!design.has_value()) {
    ADD_FAILURE() << filename << " compile failed: " << design.error().Format();
    return out;
  }
  auto solver = crave_adapter::CreateCraveSolver(
      crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = seed});
  sim::RunOptions ropts;
  ropts.backend = backend;
  ropts.threads = threads;
  ropts.prng_seed = seed;
  sim::Kernel kernel(*design, ropts);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  if (!run.has_value()) {
    ADD_FAILURE() << filename << " run failed: " << run.error().Format();
    return out;
  }
  out.s0_ok = ReadSig(*design, kernel, "s0_ok");
  out.s1_ok = ReadSig(*design, kernel, "s1_ok");
  out.s2_ok = ReadSig(*design, kernel, "s2_ok");
  out.s3_ok = ReadSig(*design, kernel, "s3_ok");
  if (design->FindSignal("top.digest").has_value()) {
    out.digest = ReadSig(*design, kernel, "digest");
  }
  out.unsat_history = solver->RecentUnsatDiagnostics();
  out.stdout_text = run->stdout_text;
  return out;
}

inline bool CoreContains(const sim::SolveOutcome& u, std::string_view name) {
  for (const auto& core : u.unsat_cores) {
    if (std::ranges::find(core, name) != core.end()) {
      return true;
    }
  }
  return false;
}

inline bool VarsContain(const sim::SolveOutcome& u, std::string_view name) {
  return std::ranges::find(u.conflicting_vars, name) != u.conflicting_vars.end();
}

}  // namespace svpp::crv_test
