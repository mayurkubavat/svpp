// =============================================================================
// tests/crv_cov/svpp_cov_transition_ucis_test.cpp
// IEEE 1800-2023 §19.5.2 Transition Bins, Options & Unified UCIS Merge/Waiver/Rank Tests
// =============================================================================

#include <gtest/gtest.h>
#include <yyjson.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/fc4sc/fc4sc_collector.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/ucis_db.hpp"

namespace {

using svpp::fc4sc_adapter::CreateFc4scCollector;
using svpp::fc4sc_adapter::ReadUcisCoverageReport;
using svpp::frontend::CompileOptions;
using svpp::frontend::CompileString;
using svpp::sim::ApplyExclusions;
using svpp::sim::CodeCoverageCollector;
using svpp::sim::ExclusionKind;
using svpp::sim::ExclusionRule;
using svpp::sim::ExclusionSet;
using svpp::sim::Kernel;
using svpp::sim::LoadExclusionFile;
using svpp::sim::MergeUnifiedUcis;
using svpp::sim::MergeUnifiedUcisFiles;
using svpp::sim::RankingScope;
using svpp::sim::RankTestsByCoverage;
using svpp::sim::RankUcisFilesByCoverage;
using svpp::sim::ReadUnifiedUcisXml;
using svpp::sim::RunOptions;
using svpp::sim::UnifiedCoverageDb;
using svpp::sim::WriteUnifiedUcisXml;

CompileOptions CovOpts() {
  CompileOptions opts;
  opts.features.enable_crv = false;
  opts.features.enable_coverage = true;
  return opts;
}

const svpp::sim::CoverageBinSummary* FindBin(const svpp::sim::CoverpointSummary& cp,
                                             std::string_view name) {
  for (const auto& b : cp.bins) {
    if (b.name == name) {
      return &b;
    }
  }
  return nullptr;
}

const svpp::sim::CoverpointSummary* FindCp(const svpp::sim::CovergroupSummary& cg,
                                           std::string_view name) {
  for (const auto& cp : cg.coverpoints) {
    if (cp.name == name) {
      return &cp;
    }
  }
  return nullptr;
}

UnifiedCoverageDb RunCovSimToDb(std::string_view test_name, std::string_view vpath,
                                const std::string& sv, bool with_code = false) {
  auto design = CompileString(std::string(vpath), sv, CovOpts());
  EXPECT_TRUE(design.has_value()) << (design.has_value() ? "" : design.error().Format());
  UnifiedCoverageDb db;
  db.test_name = std::string(test_name);
  if (!design.has_value()) {
    return db;
  }
  auto fc = CreateFc4scCollector();
  CodeCoverageCollector cc;
  if (with_code) {
    cc.Attach(*design);
  }
  Kernel kernel(*design, RunOptions{.max_time = 500});
  kernel.SetCoverageCollector(fc.get());
  if (with_code) {
    kernel.SetCodeCoverageCollector(&cc);
  }
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  db.functional = fc->BuildReport();
  if (with_code) {
    db.code = cc.BuildReport();
    db.code.SetRunContext(*design, kernel.CurrentTime());
  }
  return db;
}

// =============================================================================
// Metric 1: IEEE §19.5.2 Coverpoint Sequence Transition Bins (4 Aggregation Modes)
// =============================================================================

TEST(SvppCovTransitionUcisTest, TransitionBinsSingleSeedAllOperatorsAndOverlapping) {
  const std::string sv = R"sv(
module top;
  covergroup cg_trans with function sample(int x, bit en, bit ill_en);
    cp_seq: coverpoint x {
      bins step3   = (0 => 1 => 2);
      bins list_tr = (0,1 => 2,3);
      bins rng_tr  = ([1:2] => [4:5]);
      bins consec3 = (3[*3]);
      bins consec_r = (7[*2:4]);
      bins grp_rep = (1 => 2)[*2];
      bins goto2   = (0 => 5[->2] => 6);
      bins goto_r  = (8 => 9[->1:3] => 10);
      bins noncon2 = (1 => 4[=2] => 6);
      bins noncon_r = (11 => 12[=1:3] => 13);
      bins ovlp    = (1 => 2 => 1);
      bins guarded = (6 => 7) iff (en);
      ignore_bins ig_tr  = (14 => 15);
      illegal_bins il_tr = (15 => 0) iff (ill_en);
    }
  endgroup

  cg_trans c;
  initial begin
    c = new();
    // 1. Overlapping (1 => 2 => 1) twice + grouped (1 => 2)[*2] once + step3 (0=>1=>2) + list_tr
    c.sample(0, 0, 0);
    c.sample(1, 0, 0);
    c.sample(2, 0, 0);  // hits step3 (0=>1=>2), list_tr (1=>2)
    c.sample(1, 0, 0);  // hits ovlp #1 (1=>2=>1)
    c.sample(2, 0, 0);  // hits grp_rep (1=>2=>1=>2), list_tr
    c.sample(1, 0, 0);  // hits ovlp #2 (1=>2=>1)
    // 2. Range step ([1:2] => [4:5]) + non-consecutive (1 => 4[=2] => 6) with trailing non-4
    c.sample(4, 0, 0);  // hits rng_tr (1=>4), 1st 4 after 1
    c.sample(9, 0, 0);
    c.sample(4, 0, 0);  // 2nd 4
    c.sample(9, 0, 0);  // non-matching sample allowed AFTER 2nd 4 in [=2]!
    c.sample(6, 0, 0);  // hits noncon2 (1 => 4[=2] => 6)!
    c.sample(4, 0, 0);  // 3rd 4 exceeds [=2], terminating earlier thread so later 6s do not re-hit!
    // 3. Guarded (6 => 7) with en=0 -> MUST NOT hit `guarded`
    c.sample(7, 0, 0);
    // 4. Consecutive repetition 7[*2:4] (hits on 2nd and 3rd 7)
    c.sample(7, 0, 0);
    // 5. Consecutive repetition 3[*3]
    c.sample(3, 0, 0);
    c.sample(3, 0, 0);
    c.sample(3, 0, 0);
    // 6. Goto repetition (0 => 5[->2] => 6): must end immediately on 2nd 5 before 6!
    c.sample(0, 0, 0);
    c.sample(5, 0, 0);
    c.sample(8, 0, 0);
    c.sample(5, 0, 0);
    c.sample(8, 0, 0);  // intervening 8 breaks goto before 6!
    c.sample(6, 0, 0);  // must NOT hit goto2 yet
    // Now proper goto: 0, 8, 5, 8, 5, 6 -> hits goto2!
    c.sample(0, 0, 0);
    c.sample(8, 0, 0);
    c.sample(5, 0, 0);
    c.sample(8, 0, 0);
    c.sample(5, 0, 0);
    c.sample(6, 0, 0);  // hits goto2!
    // 7. Goto range (8 => 9[->1:3] => 10)
    c.sample(8, 0, 0);
    c.sample(9, 0, 0);
    c.sample(10, 0, 0);  // hits goto_r!
    // 8. Non-consecutive range (11 => 12[=1:3] => 13)
    c.sample(11, 0, 0);
    c.sample(12, 0, 0);
    c.sample(2, 0, 0);
    c.sample(13, 0, 0);  // hits noncon_r!
    // 9. Guarded (6 => 7) with en=1 -> hits `guarded` once!
    c.sample(6, 1, 0);
    c.sample(7, 1, 0);
    // 10. Ignore transition (14 => 15) + illegal (15 => 0) gated by ill_en=0 then ill_en=1
    c.sample(14, 0, 0);
    c.sample(15, 0, 0);
    c.sample(0, 0, 0);   // ill_en=0 -> MUST NOT trigger illegal!
    c.sample(15, 0, 1);
    c.sample(0, 0, 1);   // ill_en=1 -> triggers illegal_bins il_tr!
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("trans_all_ops.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto collector = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 200});
  kernel.SetCoverageCollector(collector.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  const auto rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1u);
  const auto* cp = FindCp(rep.covergroups[0], "cp_seq");
  ASSERT_NE(cp, nullptr);
  EXPECT_EQ(cp->total_bins, 12u);
  EXPECT_EQ(cp->covered_bins, 12u);
  EXPECT_DOUBLE_EQ(cp->coverage_pct, 100.0);

  auto check_hits = [&](std::string_view bname, uint64_t expected_min, bool exact = false) {
    const auto* b = FindBin(*cp, bname);
    ASSERT_NE(b, nullptr) << bname;
    EXPECT_TRUE(b->is_transition) << bname;
    if (exact) {
      EXPECT_EQ(b->hits, expected_min) << bname;
    } else {
      EXPECT_GE(b->hits, expected_min) << bname;
    }
  };
  check_hits("step3", 1u, true);
  check_hits("list_tr", 2u);
  check_hits("rng_tr", 1u, true);
  check_hits("consec3", 1u, true);
  check_hits("consec_r", 1u);
  check_hits("grp_rep", 1u, true);
  check_hits("goto2", 1u, true);
  check_hits("goto_r", 1u, true);
  check_hits("noncon2", 1u, true);
  check_hits("noncon_r", 1u, true);
  check_hits("ovlp", 2u, true);
  check_hits("guarded", 1u, true);

  ASSERT_EQ(run->illegal_bin_hits.size(), 1u);
  EXPECT_EQ(run->illegal_bin_hits[0].bin_name, "il_tr");
}

TEST(SvppCovTransitionUcisTest, TransitionBinsMultiInstanceIndependentHistory) {
  const std::string sv = R"sv(
module top;
  covergroup cg_tr with function sample(int v);
    option.per_instance = 1;
    type_option.merge_instances = 1;
    cp: coverpoint v {
      bins ab = (1 => 2);
      bins cd = (3 => 4);
    }
  endgroup

  cg_tr a, b;
  initial begin
    a = new(); a.set_inst_name("top.u_a.cg");
    b = new(); b.set_inst_name("top.u_b.cg");
    // Interleave samples: a sees 1 then 2 (hits ab); b sees 3 then 4 (hits cd).
    // Cross-talk would falsely break sequences; per-instance history keeps both exact!
    a.sample(1);
    b.sample(3);
    a.sample(2);
    b.sample(4);
    $finish;
  end
endmodule
)sv";

  const UnifiedCoverageDb db = RunCovSimToDb("trans_multi_inst", "trans_multi_inst.sv", sv);
  ASSERT_EQ(db.functional.covergroups.size(), 2u);
  EXPECT_EQ(db.functional.covergroups[0].inst_name, "top.u_a.cg");
  EXPECT_EQ(db.functional.covergroups[1].inst_name, "top.u_b.cg");
  EXPECT_DOUBLE_EQ(db.functional.covergroups[0].inst_coverage_pct, 50.0);
  EXPECT_DOUBLE_EQ(db.functional.covergroups[1].inst_coverage_pct, 50.0);
  EXPECT_DOUBLE_EQ(db.functional.covergroups[0].type_coverage_pct, 100.0);
  EXPECT_DOUBLE_EQ(db.functional.covergroups[1].type_coverage_pct, 100.0);
}

TEST(SvppCovTransitionUcisTest, TransitionBinsMultiSeedUcisMerge) {
  const std::string sv_seed1 = R"sv(
module top;
  covergroup cg_t with function sample(int v);
    cp: coverpoint v {
      bins t0 = (0 => 1 => 2);
      bins t1 = (2 => 3[->2] => 4);
    }
  endgroup
  cg_t c;
  initial begin
    c = new(); c.set_inst_name("cg_main");
    c.sample(0); c.sample(1); c.sample(2);
    $finish;
  end
endmodule
)sv";
  const std::string sv_seed2 = R"sv(
module top;
  covergroup cg_t with function sample(int v);
    cp: coverpoint v {
      bins t0 = (0 => 1 => 2);
      bins t1 = (2 => 3[->2] => 4);
    }
  endgroup
  cg_t c;
  initial begin
    c = new(); c.set_inst_name("cg_main");
    c.sample(2); c.sample(3); c.sample(9); c.sample(3); c.sample(4);
    $finish;
  end
endmodule
)sv";

  const auto tmp = std::filesystem::temp_directory_path();
  const auto f1 = tmp / "svpp_trans_seed1.ucis.xml";
  const auto f2 = tmp / "svpp_trans_seed2.ucis.xml";
  const auto fm = tmp / "svpp_trans_merged.ucis.xml";

  const UnifiedCoverageDb db1 = RunCovSimToDb("seed1", "trans_s1.sv", sv_seed1);
  const UnifiedCoverageDb db2 = RunCovSimToDb("seed2", "trans_s2.sv", sv_seed2);
  EXPECT_DOUBLE_EQ(db1.functional.total_coverage_pct, 50.0);
  EXPECT_DOUBLE_EQ(db2.functional.total_coverage_pct, 50.0);
  ASSERT_TRUE(WriteUnifiedUcisXml(db1, f1.string()).has_value());
  ASSERT_TRUE(WriteUnifiedUcisXml(db2, f2.string()).has_value());

  // Verify FC4SC ReadUcisCoverageReport round-trips transition <sequence> hit counts accurately!
  auto fc_read = ReadUcisCoverageReport(f1.string());
  ASSERT_TRUE(fc_read.has_value()) << fc_read.error().Format();
  EXPECT_DOUBLE_EQ(fc_read->total_coverage_pct, 50.0);

  auto merged = MergeUnifiedUcisFiles({f1.string(), f2.string()}, fm.string());
  ASSERT_TRUE(merged.has_value()) << merged.error().Format();
  EXPECT_DOUBLE_EQ(merged->functional.total_coverage_pct, 100.0);
  ASSERT_EQ(merged->functional.covergroups.size(), 1u);
  const auto* cp = FindCp(merged->functional.covergroups[0], "cp");
  ASSERT_NE(cp, nullptr);
  EXPECT_EQ(cp->covered_bins, 2u);
  EXPECT_EQ(cp->total_bins, 2u);

  std::filesystem::remove(f1);
  std::filesystem::remove(f2);
  std::filesystem::remove(fm);
}

TEST(SvppCovTransitionUcisTest, TransitionBinsExclusionWaiverAndRanking) {
  const std::string sv_a = R"sv(
module top;
  covergroup cg_t with function sample(int v);
    cp: coverpoint v {
      bins t0 = (0 => 1);
      bins t1 = (1 => 2);
      bins t_unreach = (7 => 0);
    }
  endgroup
  cg_t c;
  initial begin
    c = new(); c.set_inst_name("cg_main");
    c.sample(0); c.sample(1);
    $finish;
  end
endmodule
)sv";
  const std::string sv_b = R"sv(
module top;
  covergroup cg_t with function sample(int v);
    cp: coverpoint v {
      bins t0 = (0 => 1);
      bins t1 = (1 => 2);
      bins t_unreach = (7 => 0);
    }
  endgroup
  cg_t c;
  initial begin
    c = new(); c.set_inst_name("cg_main");
    c.sample(1); c.sample(2);
    $finish;
  end
endmodule
)sv";

  const UnifiedCoverageDb db_a = RunCovSimToDb("t_ab", "tr_a.sv", sv_a);
  const UnifiedCoverageDb db_b = RunCovSimToDb("t_bc", "tr_b.sv", sv_b);
  UnifiedCoverageDb db_dup = db_a;
  db_dup.test_name = "t_dup";

  ExclusionSet excl;
  excl.rules.push_back(ExclusionRule{
      .id = "W-TR-01",
      .kind = ExclusionKind::kCoverpointBin,
      .scope = "cg_main",
      .target = "cp.t_unreach",
      .rationale = "Reset state 7 cannot transition to 0 without POR",
      .author = "dv_arch",
  });

  const std::vector<UnifiedCoverageDb> list{db_a, db_dup, db_b};
  auto merged = MergeUnifiedUcis(list);
  ASSERT_TRUE(merged.has_value());
  const auto audit = ApplyExclusions(*merged, excl);
  EXPECT_NEAR(audit.func_pct_before, 200.0 / 3.0, 0.01);
  EXPECT_DOUBLE_EQ(audit.func_pct_after, 100.0);
  EXPECT_EQ(audit.total_excluded_items, 1u);

  const auto rank = RankTestsByCoverage(list, RankingScope::kFunctionalOnly, &excl);
  EXPECT_EQ(rank.selected_count, 2u);
  EXPECT_EQ(rank.redundant_count, 1u);
  EXPECT_DOUBLE_EQ(rank.achieved_pct, 100.0);
}

// =============================================================================
// Metric 2: Wildcard, `iff`, and `with (item)` Functional Coverage (4 Modes)
// =============================================================================

TEST(SvppCovTransitionUcisTest, WildcardIffWithSingleSeed) {
  const std::string sv = R"sv(
module top;
  covergroup cg_w with function sample(bit [3:0] v, bit en);
    cp: coverpoint v iff (en) {
      wildcard bins hi_even = { 4'b1??0 };  // 8, 10, 12, 14
      bins low_odd[] = {[0:7]} with (item % 2 == 1);  // 1, 3, 5, 7
      bins gated = {2} iff (v == 4'd2);
    }
  endgroup
  cg_w c;
  initial begin
    c = new();
    c.sample(4'd8, 0);  // en=0 -> ignored!
    c.sample(4'd8, 1);
    c.sample(4'd1, 1); c.sample(4'd3, 1); c.sample(4'd5, 1); c.sample(4'd7, 1);
    c.sample(4'd2, 1);
    $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db = RunCovSimToDb("wc_single", "wc_single.sv", sv);
  ASSERT_EQ(db.functional.covergroups.size(), 1u);
  const auto* cp = FindCp(db.functional.covergroups[0], "cp");
  ASSERT_NE(cp, nullptr);
  EXPECT_EQ(cp->total_bins, 6u);
  EXPECT_EQ(cp->covered_bins, 6u);
  EXPECT_DOUBLE_EQ(cp->coverage_pct, 100.0);
  const auto* b = FindBin(*cp, "hi_even");
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(b->hits, 1u);
}

TEST(SvppCovTransitionUcisTest, WildcardIffWithMultiInstanceHierarchy) {
  const std::string sv = R"sv(
module sub #(parameter bit [3:0] VAL = 4'd0) (input logic clk);
  covergroup cg_sub @(posedge clk);
    option.per_instance = 1;
    type_option.merge_instances = 1;
    cp: coverpoint VAL {
      wildcard bins low_nib = { 4'b00?? };
      bins hi_even = {[8:15]} with (item % 2 == 0);
    }
  endgroup
  cg_sub cg;
  initial cg = new();
endmodule

module top;
  logic clk = 0;
  sub #(4'd2)  u_lo(.clk(clk));
  sub #(4'd10) u_hi(.clk(clk));
  initial begin
    #5 clk = 1; #5 clk = 0;
    $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db = RunCovSimToDb("wc_multi_inst", "wc_multi_inst.sv", sv);
  ASSERT_EQ(db.functional.covergroups.size(), 2u);
  EXPECT_DOUBLE_EQ(db.functional.covergroups[0].inst_coverage_pct, 50.0);
  EXPECT_DOUBLE_EQ(db.functional.covergroups[1].inst_coverage_pct, 50.0);
  EXPECT_DOUBLE_EQ(db.functional.covergroups[0].type_coverage_pct, 100.0);
}

TEST(SvppCovTransitionUcisTest, WildcardIffWithMultiSeedUcisMerge) {
  const std::string sv1 = R"sv(
module top;
  covergroup cg_w with function sample(bit [3:0] v);
    cp: coverpoint v {
      wildcard bins b0 = { 4'b0??0 };
      bins b1 = {[0:15]} with ($onehot(item));
    }
  endgroup
  cg_w c;
  initial begin c = new(); c.set_inst_name("cg_w"); c.sample(4'b0110); $finish; end
endmodule
)sv";
  const std::string sv2 = R"sv(
module top;
  covergroup cg_w with function sample(bit [3:0] v);
    cp: coverpoint v {
      wildcard bins b0 = { 4'b0??0 };
      bins b1 = {[0:15]} with ($onehot(item));
    }
  endgroup
  cg_w c;
  initial begin c = new(); c.set_inst_name("cg_w"); c.sample(4'b0001); $finish; end
endmodule
)sv";
  const UnifiedCoverageDb d1 = RunCovSimToDb("s1", "wc_s1.sv", sv1);
  const UnifiedCoverageDb d2 = RunCovSimToDb("s2", "wc_s2.sv", sv2);
  EXPECT_DOUBLE_EQ(d1.functional.total_coverage_pct, 50.0);
  EXPECT_DOUBLE_EQ(d2.functional.total_coverage_pct, 50.0);
  const std::vector<UnifiedCoverageDb> dbs{d1, d2};
  auto m = MergeUnifiedUcis(dbs);
  ASSERT_TRUE(m.has_value());
  EXPECT_DOUBLE_EQ(m->functional.total_coverage_pct, 100.0);
}

TEST(SvppCovTransitionUcisTest, WildcardIffWithExclusionAndRanking) {
  const std::string sv1 = R"sv(
module top;
  covergroup cg_w with function sample(bit [3:0] v);
    cp: coverpoint v {
      wildcard bins b0 = { 4'b00?? };
      bins b1 = {[0:15]} with (item == 8);
      bins b_waived = {[0:15]} with (item == 15);
    }
  endgroup
  cg_w c;
  initial begin c = new(); c.set_inst_name("cg_w"); c.sample(4'd1); $finish; end
endmodule
)sv";
  const std::string sv2 = R"sv(
module top;
  covergroup cg_w with function sample(bit [3:0] v);
    cp: coverpoint v {
      wildcard bins b0 = { 4'b00?? };
      bins b1 = {[0:15]} with (item == 8);
      bins b_waived = {[0:15]} with (item == 15);
    }
  endgroup
  cg_w c;
  initial begin c = new(); c.set_inst_name("cg_w"); c.sample(4'd8); $finish; end
endmodule
)sv";
  const UnifiedCoverageDb d1 = RunCovSimToDb("wc_t1", "wcr1.sv", sv1);
  const UnifiedCoverageDb d2 = RunCovSimToDb("wc_t2", "wcr2.sv", sv2);
  UnifiedCoverageDb d3 = d1;
  d3.test_name = "wc_t3_dup";

  ExclusionSet excl;
  excl.rules.push_back(ExclusionRule{
      .id = "W-WC-01",
      .kind = ExclusionKind::kCoverpointBin,
      .scope = "*",
      .target = "cp.b_waived",
      .rationale = "Reserved opcode 15",
      .author = "dv_lead",
  });
  const std::vector<UnifiedCoverageDb> list{d1, d2, d3};
  const auto rank = RankTestsByCoverage(list, RankingScope::kFunctionalOnly, &excl);
  EXPECT_EQ(rank.selected_count, 2u);
  EXPECT_EQ(rank.redundant_count, 1u);
  EXPECT_DOUBLE_EQ(rank.achieved_pct, 100.0);
}

// =============================================================================
// Metric 3: Cross `binsof`/`intersect`/`ignore_bins`/`illegal_bins` (4 Modes)
// =============================================================================

TEST(SvppCovTransitionUcisTest, CrossBinsofIllegalSingleSeed) {
  const std::string sv = R"sv(
module top;
  covergroup cg_x with function sample(bit a, bit b);
    cp_a: coverpoint a { bins a0 = {0}; bins a1 = {1}; }
    cp_b: coverpoint b { bins b0 = {0}; bins b1 = {1}; }
    cx: cross cp_a, cp_b {
      ignore_bins ig = binsof(cp_a.a0) && binsof(cp_b.b0);
      illegal_bins il = binsof(cp_a.a1) && binsof(cp_b.b1);
    }
  endgroup
  cg_x c;
  initial begin
    c = new();
    c.sample(0, 1);
    c.sample(1, 0);
    $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db = RunCovSimToDb("cx_single", "cx_single.sv", sv);
  ASSERT_EQ(db.functional.covergroups.size(), 1u);
  ASSERT_EQ(db.functional.covergroups[0].crosses.size(), 1u);
  const auto& cx = db.functional.covergroups[0].crosses[0];
  EXPECT_EQ(cx.total_bins, 2u);
  EXPECT_EQ(cx.covered_bins, 2u);
  EXPECT_DOUBLE_EQ(cx.coverage_pct, 100.0);
  EXPECT_GE(cx.bins.size(), 2u);
}

TEST(SvppCovTransitionUcisTest, CrossBinsofIllegalMultiInstanceHierarchy) {
  const std::string sv = R"sv(
module top;
  covergroup cg_x with function sample(bit a, bit b);
    option.per_instance = 1;
    type_option.merge_instances = 1;
    cp_a: coverpoint a { bins a0 = {0}; bins a1 = {1}; }
    cp_b: coverpoint b { bins b0 = {0}; bins b1 = {1}; }
    cx: cross cp_a, cp_b {
      ignore_bins ig = binsof(cp_a.a0) && binsof(cp_b.b0);
      ignore_bins ig2 = binsof(cp_a.a1) && binsof(cp_b.b1);
    }
  endgroup
  cg_x i0, i1;
  initial begin
    i0 = new(); i0.set_inst_name("top.u0.cx");
    i1 = new(); i1.set_inst_name("top.u1.cx");
    i0.sample(0, 1);
    i1.sample(1, 0);
    $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db = RunCovSimToDb("cx_multi", "cx_multi.sv", sv);
  ASSERT_EQ(db.functional.covergroups.size(), 2u);
  EXPECT_DOUBLE_EQ(db.functional.covergroups[0].crosses[0].coverage_pct, 50.0);
  EXPECT_DOUBLE_EQ(db.functional.covergroups[1].crosses[0].coverage_pct, 50.0);
  EXPECT_DOUBLE_EQ(db.functional.covergroups[0].type_coverage_pct, 100.0);
}

TEST(SvppCovTransitionUcisTest, CrossBinsofIllegalMultiSeedUcisMerge) {
  const std::string sv1 = R"sv(
module top;
  covergroup cg_x with function sample(bit a, bit b);
    cp_a: coverpoint a { bins a0 = {0}; bins a1 = {1}; }
    cp_b: coverpoint b { bins b0 = {0}; bins b1 = {1}; }
    cx: cross cp_a, cp_b;
  endgroup
  cg_x c;
  initial begin c = new(); c.set_inst_name("cg_x"); c.sample(0, 0); c.sample(0, 1); $finish; end
endmodule
)sv";
  const std::string sv2 = R"sv(
module top;
  covergroup cg_x with function sample(bit a, bit b);
    cp_a: coverpoint a { bins a0 = {0}; bins a1 = {1}; }
    cp_b: coverpoint b { bins b0 = {0}; bins b1 = {1}; }
    cx: cross cp_a, cp_b;
  endgroup
  cg_x c;
  initial begin c = new(); c.set_inst_name("cg_x"); c.sample(1, 0); c.sample(1, 1); $finish; end
endmodule
)sv";
  const auto tmp = std::filesystem::temp_directory_path();
  const auto f1 = tmp / "svpp_cx_s1.ucis.xml";
  const auto f2 = tmp / "svpp_cx_s2.ucis.xml";
  const UnifiedCoverageDb d1 = RunCovSimToDb("cx_s1", "cx_s1.sv", sv1);
  const UnifiedCoverageDb d2 = RunCovSimToDb("cx_s2", "cx_s2.sv", sv2);
  EXPECT_DOUBLE_EQ(d1.functional.covergroups[0].crosses[0].coverage_pct, 50.0);
  EXPECT_DOUBLE_EQ(d2.functional.covergroups[0].crosses[0].coverage_pct, 50.0);
  ASSERT_TRUE(WriteUnifiedUcisXml(d1, f1.string()).has_value());
  ASSERT_TRUE(WriteUnifiedUcisXml(d2, f2.string()).has_value());
  auto m = MergeUnifiedUcisFiles({f1.string(), f2.string()});
  std::filesystem::remove(f1);
  std::filesystem::remove(f2);
  ASSERT_TRUE(m.has_value()) << m.error().Format();
  EXPECT_DOUBLE_EQ(m->functional.covergroups[0].crosses[0].coverage_pct, 100.0);
  EXPECT_EQ(m->functional.covergroups[0].crosses[0].covered_bins, 4u);
}

TEST(SvppCovTransitionUcisTest, CrossBinsofIllegalExclusionAndRanking) {
  const std::string sv1 = R"sv(
module top;
  covergroup cg_x with function sample(bit a, bit b);
    cp_a: coverpoint a { bins a0 = {0}; bins a1 = {1}; }
    cp_b: coverpoint b { bins b0 = {0}; bins b1 = {1}; }
    cx: cross cp_a, cp_b;
  endgroup
  cg_x c;
  initial begin c = new(); c.set_inst_name("cg_x"); c.sample(0, 0); c.sample(0, 1); $finish; end
endmodule
)sv";
  const std::string sv2 = R"sv(
module top;
  covergroup cg_x with function sample(bit a, bit b);
    cp_a: coverpoint a { bins a0 = {0}; bins a1 = {1}; }
    cp_b: coverpoint b { bins b0 = {0}; bins b1 = {1}; }
    cx: cross cp_a, cp_b;
  endgroup
  cg_x c;
  initial begin c = new(); c.set_inst_name("cg_x"); c.sample(1, 0); $finish; end
endmodule
)sv";
  const UnifiedCoverageDb d1 = RunCovSimToDb("cx_t1", "cxr1.sv", sv1);
  const UnifiedCoverageDb d2 = RunCovSimToDb("cx_t2", "cxr2.sv", sv2);
  const std::vector<UnifiedCoverageDb> list{d1, d2};
  auto merged = MergeUnifiedUcis(list);
  ASSERT_TRUE(merged.has_value());
  EXPECT_DOUBLE_EQ(merged->functional.covergroups[0].crosses[0].coverage_pct, 75.0);

  ExclusionSet excl;
  excl.rules.push_back(ExclusionRule{
      .id = "W-CX-01",
      .kind = ExclusionKind::kCrossBin,
      .scope = "cg_x",
      .target = "cx.a1,b1",
      .rationale = "Mutually exclusive request signals",
      .author = "dv_lead",
  });
  const auto audit = ApplyExclusions(*merged, excl);
  EXPECT_EQ(audit.total_excluded_items, 1u);
  EXPECT_DOUBLE_EQ(merged->functional.covergroups[0].crosses[0].coverage_pct, 100.0);

  const auto rank = RankTestsByCoverage(list, RankingScope::kFunctionalOnly, &excl);
  EXPECT_EQ(rank.selected_count, 2u);
  EXPECT_DOUBLE_EQ(rank.achieved_pct, 100.0);
}

// =============================================================================
// Metric 4: IEEE §19.7 Options, `per_instance`, `merge_instances`, `start`/`stop`/`set_inst_name`
// =============================================================================

TEST(SvppCovTransitionUcisTest, OptionsPerInstStartStopSetInstNameSingleSeed) {
  const std::string sv = R"sv(
module top;
  covergroup cg_opt with function sample(bit [3:0] x);
    option.per_instance = 1;
    option.at_least = 2;
    option.weight = 3;
    option.goal = 95;
    option.auto_bin_max = 4;
    cp: coverpoint x;
  endgroup

  cg_opt c;
  int cov_paused = -1;
  int cov_resumed = -1;
  initial begin
    c = new();
    c.set_inst_name("top.dut.cg_custom");
    c.stop();
    c.sample(0); c.sample(0);  // paused -> must not count!
    cov_paused = c.get_inst_coverage();
    c.start();
    c.sample(0); c.sample(1);  // bin [0:3] hits=2 (>= at_least) -> 25%
    c.sample(4); c.sample(5);  // bin [4:7] hits=2 (>= at_least) -> 50%
    cov_resumed = c.get_inst_coverage();
    $finish;
  end
endmodule
)sv";
  auto design = CompileString("cov_opt_single.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto fc = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 100});
  kernel.SetCoverageCollector(fc.get());
  ASSERT_TRUE(kernel.Run().has_value());

  auto read_sig = [&](std::string_view name) {
    const auto sid = design->FindSignal("top." + std::string(name));
    EXPECT_TRUE(sid.has_value());
    return sid.has_value() ? kernel.State().ReadEffective(*sid)->ToU64().value_or(0) : 0u;
  };
  EXPECT_EQ(read_sig("cov_paused"), 0u);
  EXPECT_EQ(read_sig("cov_resumed"), 50u);

  const auto rep = fc->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1u);
  EXPECT_EQ(rep.covergroups[0].inst_name, "top.dut.cg_custom");
  EXPECT_TRUE(rep.covergroups[0].per_instance);
  EXPECT_EQ(rep.covergroups[0].at_least, 2u);
  EXPECT_EQ(rep.covergroups[0].weight, 3u);
  EXPECT_EQ(rep.covergroups[0].goal, 95u);
  EXPECT_EQ(rep.covergroups[0].auto_bin_max, 4u);
}

TEST(SvppCovTransitionUcisTest, OptionsMergeInstancesVsPerInstanceMultiInst) {
  const std::string sv = R"sv(
module top;
  covergroup cg_m with function sample(bit [1:0] x);
    option.per_instance = 1;
    type_option.merge_instances = 1;
    cp: coverpoint x { bins b0 = {0}; bins b1 = {1}; }
  endgroup
  covergroup cg_u with function sample(bit [1:0] x);
    option.per_instance = 1;
    type_option.merge_instances = 0;
    cp: coverpoint x { bins b0 = {0}; bins b1 = {1}; }
  endgroup

  cg_m m0, m1;
  cg_u u0, u1;
  initial begin
    m0 = new(); m0.set_inst_name("m_inst0");
    m1 = new(); m1.set_inst_name("m_inst1");
    u0 = new(); u0.set_inst_name("u_inst0");
    u1 = new(); u1.set_inst_name("u_inst1");
    m0.sample(0); m1.sample(1);
    u0.sample(0); u1.sample(1);
    $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db = RunCovSimToDb("opts_multi", "opts_multi.sv", sv);
  ASSERT_EQ(db.functional.covergroups.size(), 4u);
  for (const auto& cg : db.functional.covergroups) {
    EXPECT_DOUBLE_EQ(cg.inst_coverage_pct, 50.0);
    if (cg.type_name == "cg_m") {
      EXPECT_TRUE(cg.merge_instances);
      EXPECT_DOUBLE_EQ(cg.type_coverage_pct, 100.0);
    } else if (cg.type_name == "cg_u") {
      EXPECT_FALSE(cg.merge_instances);
      EXPECT_DOUBLE_EQ(cg.type_coverage_pct, 50.0);
    }
  }
}

TEST(SvppCovTransitionUcisTest, OptionsPerInstMultiSeedUcisMerge) {
  const std::string sv1 = R"sv(
module top;
  covergroup cg_al with function sample(bit x);
    option.per_instance = 1;
    option.at_least = 3;
    type_option.merge_instances = 1;
    cp: coverpoint x { bins z = {0}; bins o = {1}; }
  endgroup
  cg_al c;
  initial begin
    c = new(); c.set_inst_name("top.u0.cg");
    c.sample(0); c.sample(1);
    $finish;
  end
endmodule
)sv";
  const std::string sv2 = R"sv(
module top;
  covergroup cg_al with function sample(bit x);
    option.per_instance = 1;
    option.at_least = 3;
    type_option.merge_instances = 1;
    cp: coverpoint x { bins z = {0}; bins o = {1}; }
  endgroup
  cg_al c;
  initial begin
    c = new(); c.set_inst_name("top.u0.cg");
    c.sample(0); c.sample(0);
    c.sample(1); c.sample(1);
    $finish;
  end
endmodule
)sv";
  const auto tmp = std::filesystem::temp_directory_path();
  const auto f1 = tmp / "svpp_opt_s1.ucis.xml";
  const auto f2 = tmp / "svpp_opt_s2.ucis.xml";
  const UnifiedCoverageDb d1 = RunCovSimToDb("opt_s1", "opt_s1.sv", sv1);
  const UnifiedCoverageDb d2 = RunCovSimToDb("opt_s2", "opt_s2.sv", sv2);
  // Neither seed reaches at_least=3 alone (1 hit and 2 hits -> both 0%)!
  EXPECT_DOUBLE_EQ(d1.functional.total_coverage_pct, 0.0);
  EXPECT_DOUBLE_EQ(d2.functional.total_coverage_pct, 0.0);
  ASSERT_TRUE(WriteUnifiedUcisXml(d1, f1.string()).has_value());
  ASSERT_TRUE(WriteUnifiedUcisXml(d2, f2.string()).has_value());
  // Merged UCIS sums 1 + 2 = 3 hits >= at_least=3 -> 100%!
  auto m = MergeUnifiedUcisFiles({f1.string(), f2.string()});
  std::filesystem::remove(f1);
  std::filesystem::remove(f2);
  ASSERT_TRUE(m.has_value());
  EXPECT_DOUBLE_EQ(m->functional.total_coverage_pct, 100.0);
  EXPECT_EQ(m->functional.covergroups[0].inst_name, "top.u0.cg");
  EXPECT_EQ(m->functional.covergroups[0].at_least, 3u);
}

TEST(SvppCovTransitionUcisTest, OptionsPerInstExclusionAndRanking) {
  const std::string sv = R"sv(
module top;
  covergroup cg_inst with function sample(bit x);
    option.per_instance = 1;
    type_option.merge_instances = 0;
    cp: coverpoint x { bins z = {0}; bins o = {1}; }
  endgroup
  cg_inst prod, dbg;
  initial begin
    prod = new(); prod.set_inst_name("top.u_prod.cg");
    dbg  = new(); dbg.set_inst_name("top.u_dbg.cg");
    prod.sample(0); prod.sample(1);  // 100%
    // dbg untouched -> 0%
    $finish;
  end
endmodule
)sv";
  UnifiedCoverageDb db = RunCovSimToDb("opt_excl", "opt_excl.sv", sv);
  EXPECT_DOUBLE_EQ(db.functional.total_coverage_pct, 50.0);

  ExclusionSet excl;
  excl.rules.push_back(ExclusionRule{
      .id = "W-INST-01",
      .kind = ExclusionKind::kInstance,
      .scope = "top.u_dbg",
      .target = "",
      .rationale = "Debug monitor disabled in production regressions",
      .author = "dv_lead",
  });
  const auto audit = ApplyExclusions(db, excl);
  EXPECT_DOUBLE_EQ(audit.func_pct_before, 50.0);
  EXPECT_DOUBLE_EQ(audit.func_pct_after, 100.0);
  EXPECT_EQ(audit.total_excluded_items, 2u);

  const std::vector<UnifiedCoverageDb> list{db};
  const auto rank = RankTestsByCoverage(list, RankingScope::kFunctionalOnly);
  EXPECT_EQ(rank.selected_count, 1u);
  EXPECT_DOUBLE_EQ(rank.achieved_pct, 100.0);
}

// =============================================================================
// Metric 8: Unified UCIS Merge, Exclusion Waivers & Greedy Ranking (4 Modes)
// =============================================================================

TEST(SvppCovTransitionUcisTest, UcisUnifiedSingleSeedRoundTrip) {
  const std::string sv = R"sv(
module top;
  logic clk = 0;
  logic a = 0;
  logic b = 0;
  logic y = 0;
  always_comb begin
    if (a && b) y = 1'b1;
    else        y = 1'b0;
  end
  covergroup cg @(posedge clk);
    cp: coverpoint {a, b} {
      bins t01 = (2'd0 => 2'd3);
    }
  endgroup
  cg c;
  initial begin
    c = new(); c.set_inst_name("top.cg_main");
    a = 0; b = 0; #5; clk = 1; #5; clk = 0;
    a = 1; b = 1; #5; clk = 1; #5; clk = 0;
    $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db = RunCovSimToDb("unified_single", "unified_single.sv", sv, true);
  const auto path = std::filesystem::temp_directory_path() / "svpp_unified_rt.ucis.xml";
  ASSERT_TRUE(WriteUnifiedUcisXml(db, path.string()).has_value());
  auto loaded = ReadUnifiedUcisXml(path.string());
  std::filesystem::remove(path);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();

  EXPECT_DOUBLE_EQ(loaded->functional.total_coverage_pct, 100.0);
  EXPECT_EQ(loaded->code.line_summary.covered, db.code.line_summary.covered);
  EXPECT_EQ(loaded->code.branch_summary.covered, db.code.branch_summary.covered);
  EXPECT_EQ(loaded->code.condition_summary.covered, db.code.condition_summary.covered);
  EXPECT_EQ(loaded->code.toggle_summary.covered, db.code.toggle_summary.covered);
}

TEST(SvppCovTransitionUcisTest, UcisUnifiedMultiInstanceHierarchyRoundTrip) {
  const std::string sv = R"sv(
module worker(input logic en, input logic sel, output logic out);
  always_comb begin
    if (en && sel) out = 1'b1;
    else           out = 1'b0;
  end
endmodule

module top;
  logic e0 = 1, s0 = 1, o0;
  logic e1 = 0, s1 = 1, o1;
  worker u0(.en(e0), .sel(s0), .out(o0));
  worker u1(.en(e1), .sel(s1), .out(o1));
  initial begin
    #5 e0 = 1; s0 = 0;
    #5 $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db = RunCovSimToDb("unified_hier", "unified_hier.sv", sv, true);
  const auto path = std::filesystem::temp_directory_path() / "svpp_unified_hier.ucis.xml";
  ASSERT_TRUE(WriteUnifiedUcisXml(db, path.string()).has_value());
  auto loaded = ReadUnifiedUcisXml(path.string());
  std::filesystem::remove(path);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();

  bool found_worker = false;
  for (const auto& m : loaded->code.modules) {
    if (m.module_name == "worker") {
      found_worker = true;
      EXPECT_EQ(m.instance_count, 2u);
      EXPECT_DOUBLE_EQ(m.mcdc_summary.pct, 100.0);
    }
  }
  EXPECT_TRUE(found_worker);
}

TEST(SvppCovTransitionUcisTest, UcisMultiSeedMergeAndCliIntegration) {
  const std::string sv_base_prefix = R"sv(
module top;
  logic a = 0, b = 0, y = 0;
  always_comb begin
    if (a && b) y = 1'b1;
    else        y = 1'b0;
  end
  covergroup cg with function sample(bit [1:0] v);
    cp: coverpoint v { bins b0 = {0}; bins b1 = {1}; bins b2 = {2}; }
  endgroup
  cg c;
  initial begin
    c = new(); c.set_inst_name("top.cg");
)sv";
  const std::string sv1 =
      sv_base_prefix + "a=1; b=1; #5; a=1; b=0; #5; c.sample(0); $finish; end endmodule\n";
  const std::string sv2 = sv_base_prefix + "a=0; b=1; #5; c.sample(1); $finish; end endmodule\n";
  const std::string sv3 = sv_base_prefix + "a=0; b=0; #5; c.sample(2); $finish; end endmodule\n";

  const auto tmp = std::filesystem::temp_directory_path() / "svpp_ucis_cli_merge";
  std::filesystem::create_directories(tmp);
  const auto f1 = tmp / "seed1.xml";
  const auto f2 = tmp / "seed2.xml";
  const auto f3 = tmp / "seed3.xml";
  const auto fm = tmp / "merged.xml";

  ASSERT_TRUE(
      WriteUnifiedUcisXml(RunCovSimToDb("seed1", "m.sv", sv1, true), f1.string()).has_value());
  ASSERT_TRUE(
      WriteUnifiedUcisXml(RunCovSimToDb("seed2", "m.sv", sv2, true), f2.string()).has_value());
  ASSERT_TRUE(
      WriteUnifiedUcisXml(RunCovSimToDb("seed3", "m.sv", sv3, true), f3.string()).has_value());

  auto merged = MergeUnifiedUcisFiles({f1.string(), f2.string(), f3.string()}, fm.string());
  ASSERT_TRUE(merged.has_value()) << merged.error().Format();
  EXPECT_DOUBLE_EQ(merged->functional.total_coverage_pct, 100.0);
  EXPECT_DOUBLE_EQ(merged->code.mcdc_summary.pct, 100.0);

#ifdef SVPP_CLI_BIN_PATH
  const auto cli_out = tmp / "cli_merged.xml";
  const std::string cmd = std::string("\"") + SVPP_CLI_BIN_PATH + "\" cov-merge \"" + f1.string() +
                          "\" \"" + f2.string() + "\" \"" + f3.string() + "\" -o \"" +
                          cli_out.string() + "\"";
  EXPECT_EQ(std::system(cmd.c_str()), 0);
  auto cli_db = ReadUnifiedUcisXml(cli_out.string());
  ASSERT_TRUE(cli_db.has_value()) << cli_db.error().Format();
  EXPECT_DOUBLE_EQ(cli_db->functional.total_coverage_pct, 100.0);
  EXPECT_DOUBLE_EQ(cli_db->code.mcdc_summary.pct, 100.0);
#endif
  std::filesystem::remove_all(tmp);
}

TEST(SvppCovTransitionUcisTest, UcisExclusionJsonWaiversAndGreedyRanking) {
  const std::string sv_prefix = R"sv(
module top;
  logic [1:0] mode = 2'd0;
  logic out_v = 1'b0;
  always_comb begin
    case (mode)
      2'd0: out_v = 1'b0;
      2'd1: out_v = 1'b1;
      2'd2: out_v = 1'b1;
      default: out_v = 1'b0;
    endcase
  end
  covergroup cg with function sample(bit [1:0] m);
    cp: coverpoint m { bins m0 = {0}; bins m1 = {1}; bins m2 = {2}; bins m3 = {3}; }
  endgroup
  cg c;
  initial begin
    c = new(); c.set_inst_name("top.cg");
)sv";
  const std::string sv_big =
      sv_prefix +
      "mode=2'd0; #2; c.sample(0); mode=2'd1; #2; c.sample(1); $finish; end endmodule\n";
  const std::string sv_extra = sv_prefix + "mode=2'd2; #2; c.sample(2); $finish; end endmodule\n";
  const std::string sv_sub = sv_prefix + "mode=2'd0; #2; c.sample(0); $finish; end endmodule\n";

  const auto tmp = std::filesystem::temp_directory_path() / "svpp_ucis_rank_waive";
  std::filesystem::create_directories(tmp);
  const auto f_big = tmp / "test_big.xml";
  const auto f_extra = tmp / "test_extra.xml";
  const auto f_sub = tmp / "test_subset.xml";
  const auto f_dup = tmp / "test_dup.xml";
  const auto f_excl = tmp / "waivers.json";

  ASSERT_TRUE(WriteUnifiedUcisXml(RunCovSimToDb("test_big", "r.sv", sv_big, true), f_big.string())
                  .has_value());
  ASSERT_TRUE(
      WriteUnifiedUcisXml(RunCovSimToDb("test_extra", "r.sv", sv_extra, true), f_extra.string())
          .has_value());
  ASSERT_TRUE(
      WriteUnifiedUcisXml(RunCovSimToDb("test_subset", "r.sv", sv_sub, true), f_sub.string())
          .has_value());
  ASSERT_TRUE(WriteUnifiedUcisXml(RunCovSimToDb("test_dup", "r.sv", sv_big, true), f_dup.string())
                  .has_value());

  {
    std::ofstream ef(f_excl);
    ef << R"json({
  "schema": "svpp.cov_exclusions/1",
  "waivers": [
    {
      "id": "W-FUNC-01",
      "kind": "coverpoint_bin",
      "scope": "top.cg",
      "target": "cp.m3",
      "rationale": "Mode 3 reserved by architecture spec",
      "author": "dv_architect"
    },
    {
      "id": "W-BR-01",
      "kind": "branch",
      "scope": "top",
      "target": "default",
      "rationale": "Default case unreachable with 2-bit legal modes",
      "author": "dv_architect"
    }
  ]
})json";
  }

  auto excl = LoadExclusionFile(f_excl.string());
  ASSERT_TRUE(excl.has_value()) << excl.error().Format();
  ASSERT_EQ(excl->rules.size(), 2u);

  // Merge all 4 + apply waivers, verify audit JSON and 100% functional coverage.
  auto merged =
      MergeUnifiedUcisFiles({f_big.string(), f_extra.string(), f_sub.string(), f_dup.string()});
  ASSERT_TRUE(merged.has_value());
  const auto audit = ApplyExclusions(*merged, *excl);
  EXPECT_DOUBLE_EQ(audit.func_pct_before, 75.0);
  EXPECT_DOUBLE_EQ(audit.func_pct_after, 100.0);
  EXPECT_GE(audit.total_excluded_items, 2u);
  const std::string audit_json = svpp::sim::FormatExclusionAuditJson(audit);
  yyjson_doc* adoc = yyjson_read(audit_json.data(), audit_json.size(), 0);
  ASSERT_NE(adoc, nullptr) << audit_json;
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(adoc), "schema")),
               "svpp.cov_exclusion_audit/1");
  yyjson_doc_free(adoc);

  // Greedy ranking: test_big + test_extra cover everything; test_subset and test_dup are redundant!
  auto ranked =
      RankUcisFilesByCoverage({f_sub.string(), f_dup.string(), f_big.string(), f_extra.string()},
                              RankingScope::kCombined, &*excl);
  ASSERT_TRUE(ranked.has_value()) << ranked.error().Format();
  EXPECT_EQ(ranked->selected_count, 2u);
  EXPECT_EQ(ranked->redundant_count, 2u);
  ASSERT_EQ(ranked->ranked_tests.size(), 4u);
  EXPECT_FALSE(ranked->ranked_tests[0].redundant);
  EXPECT_FALSE(ranked->ranked_tests[1].redundant);
  EXPECT_TRUE(ranked->ranked_tests[2].redundant);
  EXPECT_TRUE(ranked->ranked_tests[3].redundant);
  EXPECT_EQ(ranked->ranked_tests[2].incremental_covered, 0u);
  EXPECT_EQ(ranked->ranked_tests[3].incremental_covered, 0u);

  const std::string rank_json = svpp::sim::FormatRankingReportJson(*ranked);
  yyjson_doc* rdoc = yyjson_read(rank_json.data(), rank_json.size(), 0);
  ASSERT_NE(rdoc, nullptr) << rank_json;
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(rdoc), "schema")),
               "svpp.cov_rank/1");
  yyjson_doc_free(rdoc);

#ifdef SVPP_CLI_BIN_PATH
  const auto rank_out = tmp / "cli_rank.json";
  const std::string rcmd = std::string("\"") + SVPP_CLI_BIN_PATH +
                           "\" cov-report --rank --json --exclude \"" + f_excl.string() + "\" \"" +
                           f_sub.string() + "\" \"" + f_big.string() + "\" \"" + f_extra.string() +
                           "\" > \"" + rank_out.string() + "\"";
  EXPECT_EQ(std::system(rcmd.c_str()), 0);
  std::ifstream rin(rank_out);
  std::ostringstream rss;
  rss << rin.rdbuf();
  yyjson_doc* crdoc = yyjson_read(rss.str().data(), rss.str().size(), 0);
  ASSERT_NE(crdoc, nullptr) << rss.str();
  EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(yyjson_doc_get_root(crdoc), "selected_count")), 2u);
  EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(yyjson_doc_get_root(crdoc), "redundant_count")), 1u);
  yyjson_doc_free(crdoc);
#endif
  std::filesystem::remove_all(tmp);
}

TEST(SvppCovTransitionUcisTest, WideCoverpointBinsAbove64BitsDistinctHighBits) {
  const std::string sv = R"sv(
module top;
  logic [64:0] d65;
  logic [127:0] d128;
  covergroup cg65;
    option.per_instance = 1;
    cp: coverpoint d65 {
      bins low = {65'd0};
      bins high = {65'h10000000000000000};
    }
  endgroup
  covergroup cg128;
    option.per_instance = 1;
    cp: coverpoint d128 {
      bins low = {128'd0};
      bins high = {128'h80000000000000000000000000000000};
    }
  endgroup
  int p65_one, p65_both, p128_one, p128_both;
  initial begin
    cg65 c65;
    cg128 c128;
    c65 = new();
    c128 = new();
    d65 = 65'd0; c65.sample(); p65_one = c65.get_inst_coverage();
    d65 = 65'h10000000000000000; c65.sample(); p65_both = c65.get_inst_coverage();
    d128 = 128'd0; c128.sample(); p128_one = c128.get_inst_coverage();
    d128 = 128'h80000000000000000000000000000000; c128.sample(); p128_both = c128.get_inst_coverage();
    $display("WIDE %0d %0d %0d %0d", p65_one, p65_both, p128_one, p128_both);
    $finish;
  end
endmodule
)sv";
  auto design = CompileString("wide_cov.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto fc = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 100});
  kernel.SetCoverageCollector(fc.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("WIDE 50 100 50 100"), std::string::npos) << res->stdout_text;
}

TEST(SvppCovTransitionUcisTest, ExplicitFourStateCoverpointBinsMatchExactXAndZ) {
  const std::string sv = R"sv(
module top;
  logic v;
  covergroup cg;
    option.per_instance = 1;
    cp: coverpoint v {
      bins bin_x = {1'bx};
      bins bin_z = {1'bz};
    }
  endgroup
  int pct0, pct1, pct_x, pct_xz;
  initial begin
    cg c;
    c = new();
    v = 1'b0; c.sample(); pct0 = c.get_inst_coverage();
    v = 1'b1; c.sample(); pct1 = c.get_inst_coverage();
    v = 1'bx; c.sample(); pct_x = c.get_inst_coverage();
    v = 1'bz; c.sample(); pct_xz = c.get_inst_coverage();
    $display("XZ %0d %0d %0d %0d", pct0, pct1, pct_x, pct_xz);
    $finish;
  end
endmodule
)sv";
  auto design = CompileString("xz_cov.sv", sv, CovOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto fc = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 100});
  kernel.SetCoverageCollector(fc.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("XZ 0 0 50 100"), std::string::npos) << res->stdout_text;
}

TEST(SvppCovTransitionUcisTest, UcisMergeRejectsIncompatibleBinDefinitions) {
  const std::string sv_a = R"sv(
module top;
  covergroup cg with function sample(bit v);
    option.per_instance = 1;
    cp: coverpoint v { bins alpha = {0}; bins beta = {1}; }
  endgroup
  cg c;
  initial begin c = new(); c.set_inst_name("top.cg"); c.sample(0); $finish; end
endmodule
)sv";
  const std::string sv_b_swapped = R"sv(
module top;
  covergroup cg with function sample(bit v);
    option.per_instance = 1;
    cp: coverpoint v { bins alpha = {1}; bins beta = {0}; }
  endgroup
  cg c;
  initial begin c = new(); c.set_inst_name("top.cg"); c.sample(0); $finish; end
endmodule
)sv";
  const auto tmp = std::filesystem::temp_directory_path() / "svpp_ucis_incompat";
  std::filesystem::create_directories(tmp);
  const auto fa = tmp / "model_a.xml";
  const auto fb = tmp / "model_b.xml";
  const auto fout = tmp / "merged.xml";

  const UnifiedCoverageDb da = RunCovSimToDb("model_a", "a.sv", sv_a);
  const UnifiedCoverageDb db = RunCovSimToDb("model_b", "b.sv", sv_b_swapped);
  ASSERT_TRUE(WriteUnifiedUcisXml(da, fa.string()).has_value());
  ASSERT_TRUE(WriteUnifiedUcisXml(db, fb.string()).has_value());

  // Both unified merge (including empty exclusion list) and default FC4SC merge MUST reject!
  ExclusionSet empty_excl;
  auto u_res = MergeUnifiedUcisFiles({fa.string(), fb.string()}, fout.string(), &empty_excl);
  EXPECT_FALSE(u_res.has_value());
  if (!u_res.has_value()) {
    EXPECT_NE(u_res.error().message.find("incompatible"), std::string::npos)
        << u_res.error().message;
  }

  auto f_res =
      svpp::fc4sc_adapter::MergeUcisCoverageFiles({fa.string(), fb.string()}, fout.string());
  EXPECT_FALSE(f_res.has_value());
  if (!f_res.has_value()) {
    EXPECT_NE(f_res.error().message.find("incompatible"), std::string::npos)
        << f_res.error().message;
  }

  std::filesystem::remove_all(tmp);
}

}  // namespace
