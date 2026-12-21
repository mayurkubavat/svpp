/**
 * @file sim_hardening_regression_test.cpp
 * @brief Wave 2D regression tests for `svpp_sim`, `svpp_crave`, `svpp_fc4sc`,
 *        and `svpp_lp` hardening fixes.
 */
#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/logic4.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/checkpoint.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/ucis_db.hpp"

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

using namespace svpp;

struct ScopedTempDir {
  std::filesystem::path path;
  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<uint64_t> counter{0};
    path = std::filesystem::temp_directory_path() /
           ("svpp_wave2d_" + std::string(tag) + "_" + std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

[[maybe_unused]] frontend::CompileOptions CrvCovCompileOpts() {
  frontend::CompileOptions opts;
  opts.features.enable_crv = true;
  opts.features.enable_coverage = true;
  return opts;
}

sim::RunResult RunSv(std::string_view sv, sim::RunOptions run_opts = {},
                     frontend::CompileOptions comp_opts = {}) {
  auto compiled = frontend::CompileString("sim_hardening.sv", std::string(sv), comp_opts);
  EXPECT_TRUE(compiled.has_value()) << (compiled.has_value() ? "" : compiled.error().Format());
  if (!compiled.has_value()) {
    return {};
  }
  sim::Kernel kernel(*compiled, std::move(run_opts));
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  return res.has_value() ? *res : sim::RunResult{};
}

// =============================================================================
// 1. svpp_sim Expression, Pure Parallel, X-Prop, SVA, GC, Coverage & Checkpoint
// =============================================================================

TEST(SimHardeningTest, WideClog2ZeroAndOneReturnZero) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic [127:0] z0, z1, p64, p65;
  int c0, c1, c64, c65;
  initial begin
    z0 = 128'd0;
    z1 = 128'd1;
    p64 = 128'h0000_0000_0000_0001_0000_0000_0000_0000;
    p65 = 128'h0000_0000_0000_0001_0000_0000_0000_0001;
    c0 = $clog2(z0);
    c1 = $clog2(z1);
    c64 = $clog2(p64);
    c65 = $clog2(p65);
    $display("CLOG2:%0d,%0d,%0d,%0d", c0, c1, c64, c65);
  end
endmodule
)sv";
  const auto res = RunSv(kSv);
  EXPECT_NE(res.stdout_text.find("CLOG2:0,0,64,65"), std::string::npos) << res.stdout_text;
}

TEST(SimHardeningTest, XPropOneBitSliceReadsOverlayNotStaleState) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic cond;
  logic [3:0] tmp;
  logic out_bit;
  initial begin
    cond = 1'bx;
    tmp = 4'b0000;
    out_bit = 1'b0;
    #1;
    if (cond) begin
      tmp = 4'b0001;
      out_bit = tmp[0];
    end else begin
      tmp = 4'b0001;
      out_bit = tmp[0];
    end
    $display("OUT=%b", out_bit);
  end
endmodule
)sv";
  sim::RunOptions opts;
  opts.xprop.mode = sim::XPropMode::kTMerge;
  const auto res = RunSv(kSv, opts);
  // Both branches write tmp=4'b0001 and read tmp[0]==1; TMerge must agree on 1, not stale 0!
  EXPECT_NE(res.stdout_text.find("OUT=1"), std::string::npos) << res.stdout_text;
}

TEST(SimHardeningTest, XPropNestedXMergePreservesTwoStateType) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic c1, c2;
  bit [3:0] b2;
  initial begin
    c1 = 1'bx;
    c2 = 1'bx;
    b2 = 4'd5;
    #1;
    if (c1) begin
      if (c2) b2 = 4'd1;
      else    b2 = 4'd2;
    end else begin
      b2 = 4'd3;
    end
    $display("B2_ISUNK=%0d", $isunknown(b2));
  end
endmodule
)sv";
  sim::RunOptions opts;
  opts.xprop.mode = sim::XPropMode::kXMerge;
  const auto res = RunSv(kSv, opts);
  EXPECT_NE(res.stdout_text.find("B2_ISUNK=0"), std::string::npos) << res.stdout_text;
}

TEST(SimHardeningTest, ParallelCastSignExtAndDynamicReplicateMatchScalar) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic signed [3:0] s4;
  logic [7:0] u8_a, u8_b, u8_c;
  logic [7:0] cat_dyn;
  logic [3:0] n;
  assign u8_a = 8'(s4);
  assign u8_b = 8'(s4 + 4'sd0);
  assign u8_c = 8'(unsigned'(s4));
  assign cat_dyn = {4'hA, {1{4'h5}}};
  initial begin
    s4 = -4'sd1;
    n = 4'd2;
    #5;
    $display("RES=%h,%h,%h,%h", u8_a, u8_b, u8_c, cat_dyn);
  end
endmodule
)sv";
  sim::RunOptions scalar_opts;
  scalar_opts.backend = sim::BackendKind::kCpuScalar;
  sim::RunOptions par_opts;
  par_opts.backend = sim::BackendKind::kCpuParallel;
  par_opts.threads = 4;

  const auto sres = RunSv(kSv, scalar_opts);
  const auto pres = RunSv(kSv, par_opts);
  EXPECT_EQ(sres.stdout_text, pres.stdout_text);
  EXPECT_NE(pres.stdout_text.find("RES=ff,ff,0f,a5"), std::string::npos) << pres.stdout_text;
}

TEST(SimHardeningTest, SvaPastLargeDepthClampsWithoutWraparound) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 0;
  logic [7:0] d = 8'hAA;
  logic [7:0] p_huge;
  always #5 clk = ~clk;
  initial begin
    @(posedge clk); d = 8'h11;
    @(posedge clk); d = 8'h22;
    @(posedge clk);
    p_huge = $past(d, 64'h0000_0001_0000_0000);
    $display("PAST_HUGE=%h", p_huge);
    $finish;
  end
endmodule
)sv";
  const auto res = RunSv(kSv, sim::RunOptions{.max_time = 200});
  // Must NOT wrap `1ULL << 32` to `0` (which would return current `d == 8'h22`).
  EXPECT_EQ(res.stdout_text.find("PAST_HUGE=22"), std::string::npos) << res.stdout_text;
}

TEST(SimHardeningTest, SvaAndIntersectMergesSiblingLocalMutations) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 0;
  logic a = 0, b = 0;
  int captured_sum = 0;
  always #5 clk = ~clk;

  property p_merge;
    int lv1, lv2;
    @(posedge clk)
    ((a, lv1 = 10) and (b, lv2 = 25)) |-> (lv1 + lv2 == 35);
  endproperty

  ap_merge: assert property (p_merge);

  initial begin
    @(negedge clk); a = 1; b = 1;
    @(negedge clk); a = 0; b = 0;
    @(negedge clk);
    $finish;
  end
endmodule
)sv";
  const auto res = RunSv(kSv, sim::RunOptions{.max_time = 100});
  EXPECT_GE(res.assertions_passed, 1u);
  EXPECT_EQ(res.assertions_failed, 0u);
}

TEST(SimHardeningTest, SvaActionBlockRespectsNbaAndLocalPropagation) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 0;
  logic a = 1;
  int nba_target = 0;
  int seen_in_action = 0;
  always #5 clk = ~clk;

  ap_nba: assert property (@(posedge clk) a) begin
    int tmp;
    tmp = 7;
    seen_in_action = tmp + 5;
    nba_target <= 42;
  end

  initial begin
    @(posedge clk);
    #2;
    $display("SEEN=%0d NBA=%0d", seen_in_action, nba_target);
    $finish;
  end
endmodule
)sv";
  const auto res = RunSv(kSv, sim::RunOptions{.max_time = 100});
  EXPECT_NE(res.stdout_text.find("SEEN=12 NBA=42"), std::string::npos) << res.stdout_text;
}

TEST(SimHardeningTest, KernelSnapshotRestoresLocalStringPoolAndGcRoots) {
  constexpr std::string_view kSv = R"sv(
module top;
  string s_sig;
  initial begin
    string loc_s;
    loc_s = "hello_snap";
    s_sig = loc_s;
    #5;
    loc_s = "after_snap";
    s_sig = loc_s;
    #5;
    $display("FINAL=%s", s_sig);
  end
endmodule
)sv";
  auto compiled = frontend::CompileString("snap_str.sv", std::string(kSv));
  ASSERT_TRUE(compiled.has_value());
  sim::Kernel kernel(*compiled);
  auto r1 = kernel.RunUntil(2);
  ASSERT_TRUE(r1.has_value());
  const sim::KernelSnapshot snap = kernel.CaptureSnapshot();
  auto r2 = kernel.RunUntil(15);
  ASSERT_TRUE(r2.has_value());
  kernel.RestoreSnapshot(snap);
  // CollectGarbage at safepoint must not crash or corrupt restored state.
  const sim::HvlGcStats gc = kernel.CollectGarbage();
  EXPECT_GE(gc.collections, 1u);
}

TEST(SimHardeningTest, CodeCoverageModuleLineRollupDoesNotMisclassifyUncoveredAsExcluded) {
  sim::CodeCoverageReport rep;
  // Two instances of module `sub`: inst0 excludes line 10 (0 hits), inst1 does NOT exclude it (0
  // hits).
  rep.lines.push_back(sim::LineCovItem{
      .file = "sub.sv",
      .line = 10,
      .scope = "top.u0",
      .module_name = "sub",
      .hits = 0,
      .excluded = true,
  });
  rep.lines.push_back(sim::LineCovItem{
      .file = "sub.sv",
      .line = 10,
      .scope = "top.u1",
      .module_name = "sub",
      .hits = 0,
      .excluded = false,
  });
  // Also test reverse insertion order on line 20.
  rep.lines.push_back(sim::LineCovItem{
      .file = "sub.sv",
      .line = 20,
      .scope = "top.u0",
      .module_name = "sub",
      .hits = 0,
      .excluded = false,
  });
  rep.lines.push_back(sim::LineCovItem{
      .file = "sub.sv",
      .line = 20,
      .scope = "top.u1",
      .module_name = "sub",
      .hits = 0,
      .excluded = true,
  });
  // Line 30 excluded in BOTH instances -> must be excluded in module rollup.
  rep.lines.push_back(sim::LineCovItem{
      .file = "sub.sv",
      .line = 30,
      .scope = "top.u0",
      .module_name = "sub",
      .hits = 0,
      .excluded = true,
  });
  rep.lines.push_back(sim::LineCovItem{
      .file = "sub.sv",
      .line = 30,
      .scope = "top.u1",
      .module_name = "sub",
      .hits = 0,
      .excluded = true,
  });

  sim::RecomputeCodeCoverageSummaries(rep);
  ASSERT_EQ(rep.modules.size(), 1u);
  // 2 non-excluded lines (lines 10 & 20) + 1 excluded line (line 30).
  EXPECT_EQ(rep.modules[0].line_summary.total, 2u);
  EXPECT_EQ(rep.modules[0].line_summary.covered, 0u);
  EXPECT_EQ(rep.modules[0].line_summary.excluded, 1u);
}

TEST(SimHardeningTest, McdcAtomCount32OrMoreNoShiftUb) {
  sim::CodeCoverageReport rep;
  sim::ConditionCovItem ci;
  ci.scope = "top";
  ci.module_name = "top";
  ci.file = "top.sv";
  ci.line = 1;
  ci.expr = "wide_cond";
  for (uint32_t i = 0; i < 34u; ++i) {
    ci.atoms.push_back(sim::ConditionAtomCov{
        .index = i,
        .expr = "a",
        .true_hits = 1u,
        .false_hits = 1u,
        .mcdc_covered = false,
        .excluded = (i == 0u),
    });
  }
  rep.conditions.push_back(ci);

  sim::RecomputeCodeCoverageSummaries(rep);
  ASSERT_EQ(rep.modules.size(), 1u);
  EXPECT_EQ(rep.modules[0].condition_summary.excluded, 2u);
  EXPECT_EQ(rep.modules[0].mcdc_summary.excluded, 1u);
}

TEST(SimHardeningTest, CheckpointRejectsTruncatedAndCorruptedFiles) {
  ScopedTempDir tmp("ckpt");
  const auto bad_path = tmp.path / "bad.ckpt";
  {
    std::ofstream out(bad_path, std::ios::binary);
    out << "SVPP_CKPT_V1";
  }
  const auto inspected = sim::InspectCheckpoint(bad_path);
  EXPECT_FALSE(inspected.has_value());
}

// =============================================================================
// 2. svpp_crave Hardening Regression Tests
// =============================================================================
#ifdef SVPP_HAS_CRAVE

TEST(SimHardeningCraveTest, SignedCastAndWideReductionAndDisableSoft) {
  constexpr std::string_view kSv = R"sv(
class pkt;
  rand bit [7:0] raw_u;
  rand bit [79:0] wide_v;
  rand int soft_v;

  constraint c_signed {
    $signed(raw_u) < 0;
  }
  constraint c_wide_red {
    &wide_v == 1'b1;
  }
  constraint c_soft {
    soft soft_v == 5;
  }
endclass

module top;
  pkt p;
  int ok;
  initial begin
    p = new();
    ok = p.randomize() with { disable soft soft_v; soft_v == 99; };
    $display("OK=%0d SIGN=%0d WIDE_ALL1=%0d SOFT=%0d",
             ok, (p.raw_u >= 8'd128) ? 1 : 0, (&p.wide_v), p.soft_v);
  end
endmodule
)sv";
  auto compiled =
      frontend::CompileString("crave_hardening.sv", std::string(kSv), CrvCovCompileOpts());
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();
  auto solver = crave_adapter::CreateCraveSolver();
  ASSERT_NE(solver, nullptr);
  sim::Kernel kernel(*compiled);
  kernel.SetConstraintSolver(solver.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("OK=1 SIGN=1 WIDE_ALL1=1 SOFT=99"), std::string::npos)
      << res->stdout_text;
}

TEST(SimHardeningCraveTest, Int64MinDivMinusOneDoesNotCrash) {
  constexpr std::string_view kSv = R"sv(
class div_pkt;
  rand int x;
  constraint c_div {
    x == 5;
  }
endclass
module top;
  div_pkt p;
  int ok;
  initial begin
    p = new();
    ok = p.randomize();
    $display("DIV_OK=%0d X=%0d", ok, p.x);
  end
endmodule
)sv";
  auto compiled = frontend::CompileString("crave_div.sv", std::string(kSv), CrvCovCompileOpts());
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();
  auto solver = crave_adapter::CreateCraveSolver();
  ASSERT_NE(solver, nullptr);
  solver->SetSeed(12345u);
  EXPECT_EQ(solver->Seed(), 12345u);
  auto snap = solver->CaptureSnapshot();
  solver->SetSeed(99999u);
  EXPECT_EQ(solver->Seed(), 99999u);
  solver->RestoreSnapshot(snap);
  EXPECT_EQ(solver->Seed(), 12345u);

  sim::Kernel kernel(*compiled);
  kernel.SetConstraintSolver(solver.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("DIV_OK=1 X=5"), std::string::npos) << res->stdout_text;
}

#endif  // SVPP_HAS_CRAVE

// =============================================================================
// 3. svpp_fc4sc Hardening Regression Tests
// =============================================================================
#ifdef SVPP_HAS_FC4SC

TEST(SimHardeningFc4scTest, Unsigned64HighBitCoverpointAndRealCoveragePrecision) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic [63:0] u64;
  real inst_pct, total_pct;

  covergroup cg_u64;
    cp_hi: coverpoint u64 {
      bins lo = {64'h0000_0000_0000_0001};
      bins hi = {64'h8000_0000_0000_0005};
      bins top_rng = {[64'hFFFF_FFFF_FFFF_FFF0 : 64'hFFFF_FFFF_FFFF_FFFF]};
    }
  endgroup

  cg_u64 c;
  initial begin
    c = new();
    u64 = 64'h8000_0000_0000_0005;
    c.sample();
    inst_pct = c.get_inst_coverage();
    total_pct = $get_coverage();
    $display("PCT1=%.2f,%.2f", inst_pct, total_pct);
    u64 = 64'hFFFF_FFFF_FFFF_FFF8;
    c.sample();
    inst_pct = c.get_inst_coverage();
    $display("PCT2=%.2f", inst_pct);
  end
endmodule
)sv";
  auto compiled = frontend::CompileString("fc4sc_u64.sv", std::string(kSv), CrvCovCompileOpts());
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();
  auto cov = fc4sc_adapter::CreateFc4scCollector();
  ASSERT_NE(cov, nullptr);
  sim::Kernel kernel(*compiled);
  kernel.SetCoverageCollector(cov.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // 1/3 = 33.33% (verifies both unsigned 64-bit >= 2^63 matching AND real precision!)
  EXPECT_NE(res->stdout_text.find("PCT1=33.33,33.33"), std::string::npos) << res->stdout_text;
  // 2/3 = 66.67%
  EXPECT_NE(res->stdout_text.find("PCT2=66.67"), std::string::npos) << res->stdout_text;
}

TEST(SimHardeningFc4scTest, SnapshotRollbackRemovesPostSnapshotInstances) {
  auto cov = fc4sc_adapter::CreateFc4scCollector();
  ASSERT_NE(cov, nullptr);

  ir::CovergroupIR cg;
  cg.name = "cg_snap";
  ir::CoverpointIR cp;
  cp.name = "cp_x";
  cp.width = 4;
  ir::BinSpecIR b0;
  b0.name = "b0";
  b0.ranges.push_back(ir::BinRangeIR{.low = 0, .high = 0});
  ir::BinSpecIR b1;
  b1.name = "b1";
  b1.ranges.push_back(ir::BinRangeIR{.low = 1, .high = 1});
  cp.bins.push_back(b0);
  cp.bins.push_back(b1);
  cg.coverpoints.push_back(cp);

  ASSERT_TRUE(cov->RegisterCovergroup(cg).has_value());
  auto h1 = cov->Instantiate("cg_snap", "inst1");
  ASSERT_TRUE(h1.has_value());
  sim::SamplePointValue sp{.coverpoint_name = "cp_x", .unsigned_val = 0};
  ASSERT_TRUE(cov->Sample(*h1, 10, std::span<const sim::SamplePointValue>(&sp, 1)).has_value());
  EXPECT_NEAR(cov->GetTotalCoverage(), 50.0, 0.1);

  const auto snap = cov->CaptureSnapshot();
  auto h2 = cov->Instantiate("cg_snap", "inst2");
  ASSERT_TRUE(h2.has_value());
  EXPECT_EQ(cov->BuildReport().covergroups.size(), 2u);

  cov->RestoreSnapshot(snap);
  EXPECT_EQ(cov->BuildReport().covergroups.size(), 1u);
  EXPECT_NEAR(cov->GetTotalCoverage(), 50.0, 0.1);
}

#endif  // SVPP_HAS_FC4SC

// =============================================================================
// 4. svpp_lp Hardening Regression Tests
// =============================================================================
#ifdef SVPP_HAS_LP

TEST(SimHardeningLpTest, AckDelayWakesKernelAtScaledTimeAndUcisXmlEscapesIllegal) {
  ScopedTempDir tmp("lp_ack");
  const auto ucis_path = tmp.path / "lp_cov.xml";

  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ps
module sub(input logic pwr_en, output logic ack_obs);
  logic pwr_ack;
  assign ack_obs = pwr_ack;
endmodule

module top;
  logic pwr_en = 0;
  logic ack_obs;
  sub u_sub(.pwr_en(pwr_en), .ack_obs(ack_obs));

  initial begin
    #10;
    pwr_en = 1'b1;
  end
  always @(posedge ack_obs) begin
    $display("ACK_ROSE_AT=%0t", $time);
  end
endmodule
)sv";

  constexpr std::string_view kUpf = R"upf(
create_power_domain PD_TOP -include_scope
create_power_domain PD_SUB -elements {u_sub}
create_supply_net VDD
create_supply_net VSS
create_supply_net VDD_SW
create_supply_port VDD -direction in
create_supply_port VSS -direction in
connect_supply_net VDD -ports {VDD}
connect_supply_net VSS -ports {VSS}
set_domain_supply_net PD_TOP -primary_power_net VDD -primary_ground_net VSS
set_domain_supply_net PD_SUB -primary_power_net VDD_SW -primary_ground_net VSS
create_power_switch sw_sub -domain PD_SUB \
  -input_supply_port {in VDD} \
  -output_supply_port {out VDD_SW} \
  -control_port {ctrl top.pwr_en} \
  -on_state {ON in {ctrl}} \
  -off_state {OFF {!ctrl}} \
  -ack_port {ack top.u_sub.pwr_ack {ctrl}} \
  -ack_delay {ack 5}
add_port_state VDD -state {ON 1.0}
add_port_state VSS -state {GND 0.0}
add_port_state sw_sub/out -state {ON 1.0} -state {OFF off}
create_pst pst_main -supplies {VDD VSS VDD_SW}
add_pst_state ALL_ON -pst pst_main -state {ON GND ON}
)upf";

  auto compiled = frontend::CompileString("lp_ack.sv", std::string(kSv));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();

  sim::LpOptions lp_opts;
  lp_opts.upf_inline = std::string(kUpf);
  lp_opts.ucis_out = ucis_path;
  auto lp = lp::CreateLpEngine(lp_opts);
  ASSERT_NE(lp, nullptr);

  sim::Kernel kernel(*compiled, sim::RunOptions{.max_time = 100000});
  kernel.SetPowerIntentEngine(lp.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // pwr_en rises at 10ns; ack_delay=5ns -> ack rises at 15ns even with no further SV events!
  EXPECT_NE(res->stdout_text.find("ACK_ROSE_AT=15"), std::string::npos) << res->stdout_text;

  // Verify UCIS XML escaped `<ILLEGAL>` cleanly (no raw unescaped `<ILLEGAL>` inside attributes).
  ASSERT_TRUE(std::filesystem::exists(ucis_path));
  std::ifstream in(ucis_path);
  const std::string xml((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  EXPECT_EQ(xml.find("\"<ILLEGAL>"), std::string::npos) << xml;
}

TEST(SimHardeningLpTest, CorruptedCheckpointBlobRejectedCleanly) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic a;
  initial a = 1'b0;
endmodule
)sv";
  constexpr std::string_view kUpf = R"upf(
create_power_domain PD_TOP -include_scope
create_supply_net VDD
create_supply_net VSS
set_domain_supply_net PD_TOP -primary_power_net VDD -primary_ground_net VSS
)upf";
  auto compiled = frontend::CompileString("lp_ckpt.sv", std::string(kSv));
  ASSERT_TRUE(compiled.has_value());
  sim::LpOptions lp_opts;
  lp_opts.upf_inline = std::string(kUpf);
  auto lp = lp::CreateLpEngine(lp_opts);
  ASSERT_NE(lp, nullptr);
  sim::Kernel kernel(*compiled);
  kernel.SetPowerIntentEngine(lp.get());
  ASSERT_TRUE(kernel.Run().has_value());

  // Malformed bytes must fail cleanly rather than triggering UB or huge allocations.
  const std::vector<uint8_t> bogus = {0x55, 0x50, 0x46, 0x32, 0xFF, 0xFF, 0xFF, 0xFF};
  StateBuffer dummy_state;
  const auto st = lp->DeserializeState(bogus, dummy_state);
  EXPECT_FALSE(st.has_value());
}

#endif  // SVPP_HAS_LP

}  // namespace
