// =============================================================================
// tests/crv_cov/svpp_cov_ieee_test.cpp — IEEE 1800-2023 §19 Coverage Compliance Tests
// =============================================================================

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "svpp/fc4sc/fc4sc_collector.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::fc4sc_adapter::CreateFc4scCollector;
using svpp::fc4sc_adapter::ReadUcisCoverageReport;
using svpp::frontend::CompileOptions;
using svpp::frontend::CompileString;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;

CompileOptions CovOpts() {
  CompileOptions opts;
  opts.features.enable_crv = false;
  opts.features.enable_coverage = true;
  return opts;
}

TEST(SvppCovIeeeTest, CrossBinsofIntersectNegationIgnoreAndIllegal) {
  const std::string sv = R"sv(
module top;
  covergroup cg_cross with function sample(bit [1:0] op, bit [1:0] mode);
    cp_op: coverpoint op {
      bins op0 = {0};
      bins op1 = {1};
      bins op2 = {2};
      bins op_err = {3};
    }
    cp_mode: coverpoint mode {
      bins m_idle = {0};
      bins m_norm = {1};
      bins m_fast = {2};
      bins m_dbg  = {3};
    }
    cx: cross cp_op, cp_mode {
      // Ignore (op==0, mode==m_idle): removes 1 bin
      ignore_bins ig_zero = binsof(cp_op) intersect {0} && binsof(cp_mode.m_idle);
      // Ignore (!(op in {0,1,2}) && mode==3), i.e., (op_err, m_dbg): removes 1 bin
      ignore_bins ig_neg = !binsof(cp_op) intersect {[0:2]} && binsof(cp_mode) intersect {3};
      // Illegal (op_err, m_fast): removes 1 bin from legal total & triggers illegal hit
      illegal_bins il_bad = binsof(cp_op.op_err) && binsof(cp_mode.m_fast);
    }
  endgroup

  cg_cross c;
  initial begin
    c = new();
    // Hit all 13 legal cross bins (4*4 - 2 ignored - 1 illegal = 13).
    for (int o = 0; o < 4; o++) begin
      for (int m = 0; m < 4; m++) begin
        if (o == 3 && m == 2) continue;  // save illegal for last
        #1;
        c.sample(o, m);
      end
    end
    #5;
    c.sample(3, 2);  // hits illegal cross bin `il_bad`
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("cov_cross_binsof.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto collector = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 100});
  kernel.SetCoverageCollector(collector.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  const auto rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1u);
  ASSERT_EQ(rep.covergroups[0].crosses.size(), 1u);
  EXPECT_EQ(rep.covergroups[0].crosses[0].total_bins, 13u);
  EXPECT_EQ(rep.covergroups[0].crosses[0].covered_bins, 13u);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].crosses[0].coverage_pct, 100.0);
  ASSERT_EQ(run->illegal_bin_hits.size(), 1u);
  EXPECT_EQ(run->illegal_bin_hits[0].bin_name, "il_bad");
}

TEST(SvppCovIeeeTest, IffGuardsOnCoverpointIndividualBinsAndCross) {
  const std::string sv = R"sv(
module top;
  covergroup cg_iff with function sample(int x, int y, bit cp_en, bit bin_en, bit ill_en, bit cx_en);
    cp_x: coverpoint x iff (cp_en) {
      bins b_even = {0, 2} iff (bin_en);
      bins b_odd  = {1, 3};
      illegal_bins il_two = {2} iff (ill_en);
    }
    cp_y: coverpoint y {
      bins y0 = {0};
      bins y1 = {1};
    }
    cx_xy: cross cp_x, cp_y iff (cx_en);
  endgroup

  cg_iff c;
  initial begin
    c = new();
    // 1. cp_en=0 -> neither cp_x nor cx_xy hits; cp_y hits y0.
    #1; c.sample(1, 0, 0, 1, 0, 1);
    // 2. cp_en=1, bin_en=0, ill_en=0, cx_en=0 -> x=2 hits neither b_even nor il_two; cx_xy skipped.
    #1; c.sample(2, 0, 1, 0, 0, 0);
    // 3. cp_en=1, bin_en=1, ill_en=0, cx_en=0 -> b_even hits, cx_xy still skipped!
    #1; c.sample(2, 1, 1, 1, 0, 0);
    // 4. cp_en=1, bin_en=1, ill_en=0, cx_en=1 -> b_odd hits and cx_xy records (b_odd, y1) = 1/4 (25%).
    #1; c.sample(1, 1, 1, 1, 0, 1);
    // 5. ill_en=1 with x=2 -> triggers illegal_bins il_two!
    #1; c.sample(2, 0, 1, 0, 1, 0);
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("cov_iff_all.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto collector = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 50});
  kernel.SetCoverageCollector(collector.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  const auto rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1u);
  ASSERT_EQ(rep.covergroups[0].coverpoints.size(), 2u);
  // cp_x hit both b_even (step 3) and b_odd (step 4) -> 100%
  EXPECT_DOUBLE_EQ(rep.covergroups[0].coverpoints[0].coverage_pct, 100.0);
  // Verify exact hit count of b_even == 1 (step 2 was gated off by bin_en=0!)
  ASSERT_GE(rep.covergroups[0].coverpoints[0].bins.size(), 2u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].bins[0].name, "b_even");
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].bins[0].hits, 1u);
  // cx_xy was gated off in steps 2 & 3 (cx_en=0), and only sampled once in step 4 -> 1/4 = 25%
  ASSERT_EQ(rep.covergroups[0].crosses.size(), 1u);
  EXPECT_EQ(rep.covergroups[0].crosses[0].total_bins, 4u);
  EXPECT_EQ(rep.covergroups[0].crosses[0].covered_bins, 1u);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].crosses[0].coverage_pct, 25.0);
  // Illegal bin `il_two` fired ONLY once (step 5 when ill_en=1, NOT steps 2/3).
  ASSERT_EQ(run->illegal_bin_hits.size(), 1u);
  EXPECT_EQ(run->illegal_bin_hits[0].bin_name, "il_two");
  EXPECT_EQ(run->illegal_bin_hits[0].value, 2);
}

TEST(SvppCovIeeeTest, WithItemFilteringAndWildcardBins) {
  const std::string sv = R"sv(
module top;
  covergroup cg_bins with function sample(bit [3:0] v);
    cp_with: coverpoint v {
      bins even = {[0:15]} with (item % 2 == 0);
      bins odd[] = {[0:7]} with (item % 2 == 1);
      bins pow2[] = {[0:15]} with ($onehot(item));
    }
    cp_wc: coverpoint v {
      wildcard bins low_nib  = { 4'b1??0 };  // matches 8, 10, 12, 14
      wildcard bins pat[]    = { 4'b01?x };  // matches 4, 5, 6, 7 (4 bins)
      wildcard ignore_bins ig = { 4'b00zz }; // ignores 0, 1, 2, 3
      wildcard illegal_bins il = { 4'b11?1 }; // illegal: 13, 15
    }
  endgroup

  cg_bins c;
  initial begin
    c = new();
    // Sample 1, 3, 5, 7 (hits all 4 `odd[]`, 1 & 2-missing for pow2, 4-7 missing for pat[])
    c.sample(4'd1);
    c.sample(4'd3);
    c.sample(4'd5);
    c.sample(4'd7);
    // Sample 4, 6 (completes pat[] = 4,5,6,7 and hits even & pow2(4))
    c.sample(4'd4);
    c.sample(4'd6);
    // Sample 2 and 8 (completes pow2[] = 1,2,4,8 and hits low_nib via 8 = 4'b1000)
    c.sample(4'd2);
    c.sample(4'd8);
    // Sample 9 (4'b1001) -> does NOT match low_nib (4'b1??0) and is NOT illegal (4'b11?1)
    c.sample(4'd9);
    // Sample 13 (4'b1101) -> hits wildcard illegal_bins `il`
    c.sample(4'd13);
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("cov_with_wildcard.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto collector = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 50});
  kernel.SetCoverageCollector(collector.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  const auto rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1u);
  ASSERT_EQ(rep.covergroups[0].coverpoints.size(), 2u);

  // cp_with: 1 `even` + 4 `odd[]` + 4 `pow2[]` = 9 bins, all 9 covered => 100%!
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].total_bins, 9u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].covered_bins, 9u);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].coverpoints[0].coverage_pct, 100.0);
  // `even` was hit by 4, 6, 2, 8 (4 hits — odd values 1,3,5,7,9,13 did NOT hit `even`!)
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].bins[0].name, "even");
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].bins[0].hits, 4u);

  // cp_wc: 1 `low_nib` + 4 `pat[]` = 5 bins, all 5 covered => 100%!
  EXPECT_EQ(rep.covergroups[0].coverpoints[1].total_bins, 5u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[1].covered_bins, 5u);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].coverpoints[1].coverage_pct, 100.0);
  // `low_nib` matched ONLY 8 (4'b1000) -> 1 hit (9 = 4'b1001 did NOT match!)
  EXPECT_EQ(rep.covergroups[0].coverpoints[1].bins[0].name, "low_nib");
  EXPECT_EQ(rep.covergroups[0].coverpoints[1].bins[0].hits, 1u);

  // Wildcard illegal bin `il` matched 13 (4'b1101)
  ASSERT_EQ(run->illegal_bin_hits.size(), 1u);
  EXPECT_EQ(run->illegal_bin_hits[0].bin_name, "il");
  EXPECT_EQ(run->illegal_bin_hits[0].value, 13);
}

TEST(SvppCovIeeeTest, EventTriggeredClockedCovergroupAutoSampling) {
  const std::string sv = R"sv(
module top;
  logic clk = 0;
  logic rst_n = 0;
  logic [1:0] cnt = 0;

  always #5 clk = ~clk;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) cnt <= 2'd0;
    else        cnt <= cnt + 2'd1;
  end

  covergroup cg_cnt @(posedge clk);
    cp_cnt: coverpoint cnt iff (rst_n) {
      bins v0 = {0};
      bins v1 = {1};
      bins v2 = {2};
      bins v3 = {3};
    }
  endgroup

  cg_cnt mon;
  initial begin
    mon = new();
    #12;
    rst_n = 1;
    #45;
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("cov_event_clk.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto collector = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 200});
  kernel.SetCoverageCollector(collector.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_DOUBLE_EQ(collector->GetTypeCoverage("cg_cnt"), 100.0);
  const auto rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1u);
  ASSERT_EQ(rep.covergroups[0].coverpoints.size(), 1u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].covered_bins, 4u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].total_bins, 4u);
}

TEST(SvppCovIeeeTest, PerInstanceAtLeastAutoBinMaxMergeInstancesAndUcisExport) {
  const std::string sv = R"sv(
module top;
  covergroup cg_merged with function sample(bit [7:0] x);
    option.per_instance = 1;
    option.at_least = 3;
    option.auto_bin_max = 4;
    type_option.merge_instances = 1;
    cp_auto: coverpoint x;
  endgroup

  covergroup cg_unmerged with function sample(bit [7:0] x);
    option.per_instance = 1;
    option.at_least = 2;
    option.auto_bin_max = 4;
    type_option.merge_instances = 0;
    cp_auto: coverpoint x;
  endgroup

  cg_merged m0, m1;
  cg_unmerged u0, u1;
  int m0_after_two = -1;
  int m0_final = -1;
  int m1_final = -1;
  int merged_type_cov = -1;
  int unmerged_type_cov = -1;

  initial begin
    m0 = new();
    m1 = new();
    u0 = new();
    u1 = new();

    // Auto bins over 8-bit unsigned with auto_bin_max=4: [0:63], [64:127], [128:191], [192:255].
    // Hit bins 0 and 1 TWICE on m0 -> still 0% because at_least = 3!
    m0.sample(10); m0.sample(20);
    m0.sample(70); m0.sample(80);
    m0_after_two = m0.get_inst_coverage();

    // 3rd hit on bins 0 & 1 of m0 -> m0 reaches 50%.
    m0.sample(30);
    m0.sample(90);
    m0_final = m0.get_inst_coverage();

    // 3 hits on bins 2 & 3 of m1 -> m1 reaches 50%.
    m1.sample(130); m1.sample(140); m1.sample(150);
    m1.sample(200); m1.sample(210); m1.sample(220);
    m1_final = m1.get_inst_coverage();
    merged_type_cov = cg_merged::get_coverage();

    // Same split across u0 (bins 0,1) and u1 (bins 2,3) with merge_instances=0 -> type cov = 50%.
    u0.sample(10); u0.sample(20);
    u0.sample(70); u0.sample(80);
    u1.sample(130); u1.sample(140);
    u1.sample(200); u1.sample(210);
    unmerged_type_cov = cg_unmerged::get_coverage();
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("cov_options_ucis.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto collector = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 50});
  kernel.SetCoverageCollector(collector.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  auto read_u32 = [&](std::string_view name) -> uint64_t {
    const auto sid = design->FindSignal(std::string("top.") + std::string(name));
    EXPECT_TRUE(sid.has_value()) << name;
    return sid.has_value() ? kernel.State().ReadEffective(*sid)->ToU64().value_or(0) : 0;
  };

  EXPECT_EQ(read_u32("m0_after_two"), 0u);
  EXPECT_EQ(read_u32("m0_final"), 50u);
  EXPECT_EQ(read_u32("m1_final"), 50u);
  EXPECT_EQ(read_u32("merged_type_cov"), 100u);
  EXPECT_EQ(read_u32("unmerged_type_cov"), 50u);

  // Verify BuildReport & UCIS XML export preserve all per-instance options!
  const auto rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 4u);
  EXPECT_TRUE(rep.covergroups[0].per_instance);
  EXPECT_TRUE(rep.covergroups[0].merge_instances);
  EXPECT_EQ(rep.covergroups[0].at_least, 3u);
  EXPECT_EQ(rep.covergroups[0].auto_bin_max, 4u);
  ASSERT_EQ(rep.covergroups[0].coverpoints.size(), 1u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].total_bins, 4u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].covered_bins, 2u);

  const auto ucis_path =
      std::filesystem::temp_directory_path() / "svpp_cov_ieee_options_test.ucis.xml";
  std::filesystem::remove(ucis_path);
  ASSERT_TRUE(collector->SaveUcis(ucis_path.string()).has_value());

  std::ifstream in(ucis_path);
  ASSERT_TRUE(in.is_open());
  std::ostringstream xml_buf;
  xml_buf << in.rdbuf();
  const std::string xml = xml_buf.str();
  EXPECT_NE(xml.find("per_instance=\"true\""), std::string::npos);
  EXPECT_NE(xml.find("merge_instances=\"true\""), std::string::npos);
  EXPECT_NE(xml.find("at_least=\"3\""), std::string::npos);

  const auto parsed = ReadUcisCoverageReport(ucis_path.string());
  ASSERT_TRUE(parsed.has_value()) << parsed.error().Format();
  ASSERT_EQ(parsed->covergroups.size(), 4u);
  int merged_found = 0;
  int unmerged_found = 0;
  for (const auto& cg : parsed->covergroups) {
    if (cg.inst_name.find("m0") != std::string::npos ||
        cg.inst_name.find("m1") != std::string::npos || cg.type_name == "cg_merged") {
      EXPECT_TRUE(cg.per_instance);
      EXPECT_TRUE(cg.merge_instances);
      EXPECT_EQ(cg.at_least, 3u);
      ++merged_found;
    } else if (cg.inst_name.find("u0") != std::string::npos ||
               cg.inst_name.find("u1") != std::string::npos || cg.type_name == "cg_unmerged") {
      EXPECT_TRUE(cg.per_instance);
      EXPECT_FALSE(cg.merge_instances);
      EXPECT_EQ(cg.at_least, 2u);
      ++unmerged_found;
    }
  }
  EXPECT_EQ(merged_found, 2);
  EXPECT_EQ(unmerged_found, 2);
  std::filesystem::remove(ucis_path);
}

TEST(SvppCovIeeeTest, SparseWideWildcardAndCrossBinIff) {
  const std::string sv = R"sv(
module top;
  covergroup cg_sparse with function sample(bit [31:0] w, bit a, bit b, bit bin_en, bit ill_en);
    cp_wide: coverpoint w {
      // Mixed explicit value + 16 non-contiguous don't-care bits (>4096 blocks) -> tests BOTH paths!
      wildcard bins sparse_pat = { 32'h0000_0042, 32'b1?0?1?0?1?0?1?0?1?0?1?0?1?0?1?0? };
    }
    cp_a: coverpoint a { bins a0 = {0}; bins a1 = {1}; }
    cp_b: coverpoint b { bins b0 = {0}; bins b1 = {1}; }
    cx_ab: cross cp_a, cp_b {
      bins b_00 = binsof(cp_a.a0) && binsof(cp_b.b0) iff (bin_en);
      illegal_bins il_11 = binsof(cp_a.a1) && binsof(cp_b.b1) iff (ill_en);
    }
  endgroup

  cg_sparse c;
  int cov_before_bin_en = -1;
  int cov_after_bin_en = -1;
  initial begin
    c = new();
    // 1. Sample (0,0) with bin_en=0 -> b_00 MUST NOT hit; w=0 does NOT match sparse_pat.
    c.sample(32'h0000_0000, 0, 0, 0, 0);
    // 2. Sample (1,1) with ill_en=0 -> il_11 MUST NOT trigger illegal hit!
    //    w=32'h0000_0042 matches explicit interval in mixed wildcard bin -> hits=1!
    c.sample(32'h0000_0042, 1, 1, 0, 0);
    // 3. Hit auto bins (0,1) and (1,0) and sparse wildcard patterns -> hits=2,3!
    c.sample(32'h8888_8888, 0, 1, 0, 0);
    c.sample(32'hDDDD_DDDD, 1, 0, 0, 0);
    cov_before_bin_en = c.get_inst_coverage();

    // 4. Now toggle bin_en=1 and sample (0,0) -> b_00 hits!
    c.sample(32'h0000_0000, 0, 0, 1, 0);
    cov_after_bin_en = c.get_inst_coverage();

    // 5. Now toggle ill_en=1 and sample (1,1) -> il_11 MUST trigger illegal hit!
    c.sample(32'h0000_0000, 1, 1, 0, 1);
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("cov_sparse_wc.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto collector = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 50});
  kernel.SetCoverageCollector(collector.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  auto read_u32 = [&](std::string_view name) -> uint64_t {
    const auto sid = design->FindSignal(std::string("top.") + std::string(name));
    EXPECT_TRUE(sid.has_value()) << name;
    return sid.has_value() ? kernel.State().ReadEffective(*sid)->ToU64().value_or(0) : 0;
  };
  EXPECT_LT(read_u32("cov_before_bin_en"), read_u32("cov_after_bin_en"));

  const auto rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1u);
  ASSERT_EQ(rep.covergroups[0].coverpoints.size(), 3u);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].coverpoints[0].coverage_pct, 100.0);
  ASSERT_EQ(rep.covergroups[0].coverpoints[0].bins.size(), 1u);
  // 0x42 (explicit interval) + 0x8888_8888 (bitmask) + 0xDDDD_DDDD (bitmask) = 3 hits!
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].bins[0].hits, 3u);
  // cx_ab has 3 legal cross bins (b_00 + auto (0,1) + auto (1,0)); all 3 hit => 100%!
  ASSERT_EQ(rep.covergroups[0].crosses.size(), 1u);
  EXPECT_EQ(rep.covergroups[0].crosses[0].total_bins, 3u);
  EXPECT_EQ(rep.covergroups[0].crosses[0].covered_bins, 3u);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].crosses[0].coverage_pct, 100.0);
  // il_11 fired ONLY on step 5 (ill_en=1), NOT on step 2 (ill_en=0)!
  ASSERT_EQ(run->illegal_bin_hits.size(), 1u);
  EXPECT_EQ(run->illegal_bin_hits[0].bin_name, "il_11");
}

TEST(SvppCovIeeeTest, CoverpointStructArrayDoesNotClobberCallerLocals) {
  const std::string sv = R"sv(
typedef struct {
  int arr[4];
} box_t;

module top;
  box_t s;
  int cov_out;
  int bystander_out;

  covergroup cg_t with function sample(int i);
    cp: coverpoint s.arr[i] {
      bins b20 = {20};
    }
  endgroup

  initial begin
    automatic int bystander = 999;
    automatic cg_t cg = new();
    s.arr[0] = 10;
    s.arr[1] = 20;
    s.arr[2] = 30;
    s.arr[3] = 40;
    cg.sample(1);
    cov_out = int'(cg.get_coverage());
    bystander_out = bystander;
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("cov_struct_arr_sample.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto collector = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 50});
  kernel.SetCoverageCollector(collector.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  auto read_u32 = [&](std::string_view name) -> uint64_t {
    const auto sid = design->FindSignal(std::string("top.") + std::string(name));
    EXPECT_TRUE(sid.has_value()) << name;
    return sid.has_value() ? kernel.State().ReadEffective(*sid)->ToU64().value_or(0) : 0;
  };
  EXPECT_EQ(read_u32("cov_out"), 100u);
  EXPECT_EQ(read_u32("bystander_out"), 999u);

  const auto rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1u);
  ASSERT_EQ(rep.covergroups[0].coverpoints.size(), 1u);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].coverpoints[0].coverage_pct, 100.0);
}

TEST(SvppCovIeeeTest, InheritedEmbeddedCovergroupSample) {
  const std::string sv = R"sv(
class CovBase;
  bit [1:0] mode;
  covergroup cg;
    cp_mode: coverpoint mode {
      bins b0 = {0};
      bins b1 = {1};
      bins b2 = {2};
      bins b3 = {3};
    }
  endgroup
  function new();
    cg = new();
  endfunction
endclass

class CovDerived extends CovBase;
  int extra;
  function new(int e);
    super.new();
    extra = e;
  endfunction
endclass

module top;
  initial begin
    CovDerived d;
    d = new(5);
    d.mode = 2'd0;
    d.cg.sample();
    d.mode = 2'd2;
    d.cg.sample();
    $display("COV pct=%.1f extra=%0d", d.cg.get_inst_coverage(), d.extra);
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("cov_inherited_embedded.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto collector = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 50});
  kernel.SetCoverageCollector(collector.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "COV pct=50.0 extra=5\n");

  const auto rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1u);
  ASSERT_EQ(rep.covergroups[0].coverpoints.size(), 1u);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].coverpoints[0].coverage_pct, 50.0);
}

TEST(SvppCovIeeeTest, OversizedCrossSkippedGracefullyWithoutAbortingStartup) {
  const std::string sv = R"sv(
module top;
  covergroup cg_huge_cross with function sample(bit [9:0] big_a, bit [9:0] big_b, bit x, bit y);
    cp_big_a: coverpoint big_a {
      bins a[] = {[0:1023]};
    }
    cp_big_b: coverpoint big_b {
      bins b[] = {[0:1023]};
    }
    cp_x: coverpoint x {
      bins x0 = {0};
      bins x1 = {1};
    }
    cp_y: coverpoint y {
      bins y0 = {0};
      bins y1 = {1};
    }
    // 1024 * 1024 = 1,048,576 bins (> 1,000,000 cap) with ignore_bins: must be skipped cleanly.
    cx_huge: cross cp_big_a, cp_big_b {
      ignore_bins ig0 = binsof(cp_big_a) intersect {0} && binsof(cp_big_b) intersect {0};
    }
    // Normal 2x2 = 4-bin cross: must still register and track coverage accurately.
    cx_small: cross cp_x, cp_y;
  endgroup

  cg_huge_cross c;
  initial begin
    c = new();
    #1; c.sample(10'd1, 10'd2, 1'b0, 1'b0);
    #1; c.sample(10'd3, 10'd4, 1'b0, 1'b1);
    #1; c.sample(10'd5, 10'd6, 1'b1, 1'b0);
    #1; c.sample(10'd7, 10'd8, 1'b1, 1'b1);
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("cov_oversized_cross.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto collector = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 50});
  kernel.SetCoverageCollector(collector.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  const auto rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1u);
  ASSERT_EQ(rep.covergroups[0].coverpoints.size(), 4u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].covered_bins, 4u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].total_bins, 1024u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[1].covered_bins, 4u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[1].total_bins, 1024u);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].coverpoints[2].coverage_pct, 100.0);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].coverpoints[3].coverage_pct, 100.0);

  // Oversized `cx_huge` was skipped; normal `cx_small` is present and 100% covered.
  ASSERT_EQ(rep.covergroups[0].crosses.size(), 1u);
  EXPECT_EQ(rep.covergroups[0].crosses[0].name, "cx_small");
  EXPECT_EQ(rep.covergroups[0].crosses[0].total_bins, 4u);
  EXPECT_EQ(rep.covergroups[0].crosses[0].covered_bins, 4u);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].crosses[0].coverage_pct, 100.0);

  const std::string text = svpp::fc4sc_adapter::FormatCoverageReportText(rep);
  const std::string json = svpp::fc4sc_adapter::FormatCoverageReportJson(rep);
  EXPECT_NE(text.find("cx_small"), std::string::npos);
  EXPECT_EQ(text.find("cx_huge"), std::string::npos);
  EXPECT_NE(json.find("\"cx_small\""), std::string::npos);
}

}  // namespace
