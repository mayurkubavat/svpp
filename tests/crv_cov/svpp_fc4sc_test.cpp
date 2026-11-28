// =============================================================================
// tests/crv_cov/svpp_fc4sc_test.cpp — End-to-End SV Functional Coverage Tests
// =============================================================================

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "svpp/fc4sc/fc4sc_collector.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

svpp::frontend::CompileOptions CovCompileOpts(bool enable_cov = true) {
  svpp::frontend::CompileOptions opts;
  opts.features.enable_crv = false;
  opts.features.enable_coverage = enable_cov;
  return opts;
}

class RecordingHook final : public svpp::sim::PhaseHook {
 public:
  void OnIllegalBinHit(const svpp::sim::IllegalBinHit& hit) noexcept override {
    illegal_hits.push_back(hit);
  }
  std::vector<svpp::sim::IllegalBinHit> illegal_hits;
};

TEST(SvppFc4scTest, EndToEndManualAndEventTriggeredCovergroups) {
  const std::string src = R"sv(
module top;
  logic clk = 0;
  logic [2:0] opcode = 0;
  logic en = 1;

  covergroup cg_evt @(posedge clk);
    option.per_instance = 1;
    cp_op: coverpoint opcode iff (en) {
      bins b_low  = {0, 1};
      bins b_mid  = {[2:4]};
      bins b_high = {5, 6, 7};
    }
  endgroup

  covergroup cg_manual with function sample(int x, int y);
    cp_x: coverpoint x {
      bins x0 = {0};
      bins x1 = {1};
    }
    cp_y: coverpoint y {
      bins y0 = {0};
      bins y1 = {1};
    }
    cx_xy: cross cp_x, cp_y;
  endgroup

  cg_evt evt_inst;
  cg_manual man_inst;
  int cov_inst_after = 0;
  int cov_type_after = 0;
  int cov_total_after = 0;

  initial begin
    evt_inst = new();
    man_inst = new();

    // Event-triggered samples: hit b_low (0) and b_mid (3), skip b_high via en=0
    opcode = 0; #5; clk = 1; #5; clk = 0;
    opcode = 3; #5; clk = 1; #5; clk = 0;
    en = 0;
    opcode = 6; #5; clk = 1; #5; clk = 0;

    // Test stop()/start() on manual covergroup
    man_inst.stop();
    man_inst.sample(0, 0);  // ignored while stopped
    man_inst.start();
    man_inst.sample(0, 0);
    man_inst.sample(0, 1);
    man_inst.sample(1, 0);
    man_inst.sample(1, 1);

    cov_inst_after = man_inst.get_inst_coverage();
    cov_type_after = cg_manual::get_coverage();
    cov_total_after = $get_coverage();
  end
endmodule
)sv";

  auto compiled = svpp::frontend::CompileString("fc4sc_test.sv", src, CovCompileOpts());
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();

  auto collector = svpp::fc4sc_adapter::CreateFc4scCollector();
  ASSERT_NE(collector, nullptr);

  svpp::sim::Kernel kernel(*compiled, svpp::sim::RunOptions{.max_time = 100});
  kernel.SetCoverageCollector(collector.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  // man_inst hit all 4 cross bins + 2 x bins + 2 y bins => 100%.
  EXPECT_DOUBLE_EQ(collector->GetTypeCoverage("cg_manual"), 100.0);
  // evt_inst hit 2 of 3 bins (b_high skipped because en==0) => 66.6667%.
  EXPECT_NEAR(collector->GetTypeCoverage("cg_evt"), 200.0 / 3.0, 0.1);

  const svpp::sim::CoverageReport rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 2U);
  EXPECT_TRUE(rep.illegal_hits.empty());
  const std::string text = svpp::fc4sc_adapter::FormatCoverageReportText(rep);
  const std::string json = svpp::fc4sc_adapter::FormatCoverageReportJson(rep);
  EXPECT_NE(text.find("cg_evt"), std::string::npos);
  EXPECT_NE(json.find("\"cg_manual\""), std::string::npos);
}

TEST(SvppFc4scTest, IllegalBinHitEmitsHookAndContinuesSampling) {
  const std::string src = R"sv(
module top;
  covergroup cg_ill with function sample(int a, int b);
    cp_a: coverpoint a {
      bins ok = {0, 1};
      illegal_bins bad = {7};
    }
    cp_b: coverpoint b {
      bins b0 = {0};
      bins b1 = {1};
    }
  endgroup

  cg_ill c;
  initial begin
    c = new();
    #10;
    c.sample(7, 1);  // cp_a hits illegal_bins bad, cp_b must STILL sample b1 (FC4SC-07)!
    #10;
    c.sample(0, 0);
  end
endmodule
)sv";

  auto compiled = svpp::frontend::CompileString("fc4sc_ill.sv", src, CovCompileOpts());
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();

  auto collector = svpp::fc4sc_adapter::CreateFc4scCollector();
  RecordingHook hook;
  svpp::sim::Kernel kernel(*compiled, svpp::sim::RunOptions{.max_time = 50});
  kernel.SetCoverageCollector(collector.get());
  kernel.SetPhaseHook(&hook);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  ASSERT_EQ(run->illegal_bin_hits.size(), 1U);
  ASSERT_EQ(hook.illegal_hits.size(), 1U);
  EXPECT_EQ(run->illegal_bin_hits[0].time, 10U);
  EXPECT_EQ(run->illegal_bin_hits[0].covergroup, "cg_ill");
  EXPECT_EQ(run->illegal_bin_hits[0].coverpoint, "cp_a");
  EXPECT_EQ(run->illegal_bin_hits[0].bin_name, "bad");
  EXPECT_EQ(run->illegal_bin_hits[0].value, 7);

  // cp_b was STILL sampled on the illegal sample (b=1) and second sample (b=0) => 100%!
  const svpp::sim::CoverageReport rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1U);
  ASSERT_EQ(rep.covergroups[0].coverpoints.size(), 2U);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].coverpoints[1].coverage_pct, 100.0);
}

TEST(SvppFc4scTest, KernelSnapshotAndRestoreRevertsCoverageHits) {
  const std::string src = R"sv(
module top;
  logic [1:0] v = 0;
  covergroup cg with function sample(logic [1:0] x);
    cp: coverpoint x {
      bins b0 = {0};
      bins b1 = {1};
      bins b2 = {2};
      bins b3 = {3};
    }
  endgroup
  cg inst;
  initial begin
    inst = new();
    #10; inst.sample(0);
    #10; inst.sample(1);
    #10; inst.sample(2);
    #10; inst.sample(3);
  end
endmodule
)sv";

  auto compiled = svpp::frontend::CompileString("fc4sc_snap.sv", src, CovCompileOpts());
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();

  auto collector = svpp::fc4sc_adapter::CreateFc4scCollector();
  svpp::sim::Kernel kernel(*compiled, svpp::sim::RunOptions{.max_time = 50});
  kernel.SetCoverageCollector(collector.get());

  // Capture a snapshot at t=15 (1 of 4 bins hit => 25%) while simulation runs to t=50 (100%).
  std::optional<svpp::sim::KernelSnapshot> snap;
  double cov_at_15 = -1.0;
  kernel.ScheduleAfterDelay(15, [&]() {
    cov_at_15 = collector->GetTypeCoverage("cg");
    snap = kernel.CaptureSnapshot();
  });

  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  ASSERT_TRUE(snap.has_value());
  EXPECT_DOUBLE_EQ(cov_at_15, 25.0);
  EXPECT_DOUBLE_EQ(collector->GetTypeCoverage("cg"), 100.0);

  // Restore back to t=15: coverage must revert cleanly to 25%!
  kernel.RestoreSnapshot(*snap);
  EXPECT_DOUBLE_EQ(collector->GetTypeCoverage("cg"), 25.0);
}

TEST(SvppFc4scTest, SimOnlyModeRejectsCovergroupWhenDisabled) {
  const std::string src = R"sv(
module top;
  covergroup cg;
    cp: coverpoint 1;
  endgroup
endmodule
)sv";
  auto compiled = svpp::frontend::CompileString("fc4sc_simonly.sv", src, CovCompileOpts(false));
  ASSERT_FALSE(compiled.has_value());
  EXPECT_EQ(compiled.error().code, svpp::ErrorCode::kUnsupportedConstruct);
}

}  // namespace
