/// @file svpp_sched_force_helpers.hpp
/// @brief Shared test harness helpers for IEEE 1800-2023 scheduling, force/release, and program
/// tests
/// (`SchedulingForceProgram`) suite.

#pragma once

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace svpp::test::sched_force {

using svpp::Result;
using svpp::frontend::CompileString;
using svpp::sim::AssertionOutcome;
using svpp::sim::BackendKind;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;
using svpp::sim::RunResult;

inline Result<RunResult> RunSv(std::string_view src, BackendKind backend = BackendKind::kCpuScalar,
                               uint32_t threads = 1u, std::optional<uint64_t> max_time = 500u) {
  auto design = CompileString("sched_sched_force_program.sv", std::string(src));
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  RunOptions opts;
  opts.backend = backend;
  opts.threads = threads;
  opts.max_time = max_time;
  Kernel kernel(*design, opts);
  return kernel.Run();
}

inline void ExpectScalarParallelParity(std::string_view src, std::string_view expected_stdout,
                                       uint64_t max_time = 500u, uint32_t expected_errors = 0u) {
  auto design = CompileString("sched_parallel_parity.sv", std::string(src));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  RunOptions scalar_opts;
  scalar_opts.backend = BackendKind::kCpuScalar;
  scalar_opts.threads = 1u;
  scalar_opts.max_time = max_time;
  Kernel scalar_kernel(*design, scalar_opts);
  const auto scalar_res = scalar_kernel.Run();
  ASSERT_TRUE(scalar_res.has_value()) << scalar_res.error().Format();
  EXPECT_EQ(scalar_res->stdout_text, expected_stdout);
  EXPECT_EQ(scalar_res->error_count, expected_errors);

  for (const uint32_t t : {2u, 4u}) {
    RunOptions par_opts;
    par_opts.backend = BackendKind::kCpuParallel;
    par_opts.threads = t;
    par_opts.max_time = max_time;
    Kernel par_kernel(*design, par_opts);
    const auto par_res = par_kernel.Run();
    ASSERT_TRUE(par_res.has_value()) << par_res.error().Format();
    EXPECT_EQ(par_res->stdout_text, scalar_res->stdout_text) << "threads=" << t;
    EXPECT_EQ(par_res->end_time, scalar_res->end_time) << "threads=" << t;
    EXPECT_EQ(par_res->finished_by_system_task, scalar_res->finished_by_system_task)
        << "threads=" << t;
    EXPECT_EQ(par_res->assertions_passed, scalar_res->assertions_passed) << "threads=" << t;
    EXPECT_EQ(par_res->assertions_failed, scalar_res->assertions_failed) << "threads=" << t;
    EXPECT_EQ(par_res->error_count, scalar_res->error_count) << "threads=" << t;
  }
}

inline uint32_t CountOutcome(const RunResult& res, std::string_view label,
                             AssertionOutcome outcome) {
  uint32_t n = 0;
  for (const auto& ev : res.assertion_events) {
    if (ev.label.find(label) != std::string::npos && ev.outcome == outcome) {
      ++n;
    }
  }
  return n;
}

}  // namespace svpp::test::sched_force
