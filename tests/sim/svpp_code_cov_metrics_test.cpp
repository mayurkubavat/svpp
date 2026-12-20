// =============================================================================
// tests/sim/svpp_code_cov_metrics_test.cpp
// RTL Code Coverage Tests: Line, Branch/Loops, Condition, MC/DC, 4-State Toggle & FSM
// =============================================================================

#include <gtest/gtest.h>
#include <yyjson.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/ucis_db.hpp"

namespace {

using svpp::frontend::CompileString;
using svpp::sim::ApplyExclusions;
using svpp::sim::CodeCoverageCollector;
using svpp::sim::CodeCoverageOptions;
using svpp::sim::CodeCoverageReport;
using svpp::sim::ExclusionKind;
using svpp::sim::ExclusionRule;
using svpp::sim::ExclusionSet;
using svpp::sim::Kernel;
using svpp::sim::MergeUnifiedUcis;
using svpp::sim::MergeUnifiedUcisFiles;
using svpp::sim::RankingScope;
using svpp::sim::RankTestsByCoverage;
using svpp::sim::RunOptions;
using svpp::sim::UnifiedCoverageDb;
using svpp::sim::WriteUnifiedUcisXml;

UnifiedCoverageDb RunCodeSimToDb(std::string_view test_name, std::string_view vpath,
                                 const std::string& sv, CodeCoverageOptions opts = {}) {
  auto design = CompileString(std::string(vpath), sv);
  EXPECT_TRUE(design.has_value()) << (design.has_value() ? "" : design.error().Format());
  UnifiedCoverageDb db;
  db.test_name = std::string(test_name);
  if (!design.has_value()) {
    return db;
  }
  CodeCoverageCollector cc(*design, opts);
  Kernel kernel(*design, RunOptions{.max_time = 500});
  kernel.SetCodeCoverageCollector(&cc);
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  db.code = cc.BuildReport();
  db.code.SetRunContext(*design, kernel.CurrentTime());
  return db;
}

const svpp::sim::ModuleCodeCovSummary* FindModule(const CodeCoverageReport& rep,
                                                  std::string_view name) {
  for (const auto& m : rep.modules) {
    if (m.module_name == name) {
      return &m;
    }
  }
  return nullptr;
}

const svpp::sim::ToggleSignalCov* FindToggle(const CodeCoverageReport& rep,
                                             std::string_view full_path) {
  for (const auto& t : rep.toggles) {
    if (t.full_path == full_path) {
      return &t;
    }
  }
  return nullptr;
}

const svpp::sim::FsmCovItem* FindFsm(const CodeCoverageReport& rep, std::string_view full_path) {
  for (const auto& f : rep.fsms) {
    if (f.full_path == full_path) {
      return &f;
    }
  }
  return nullptr;
}

// =============================================================================
// Metric 5: RTL Line & Branch Coverage (if/else, case/casez/casex/default, ?:, loops)
// =============================================================================

TEST(SvppCodeCovMetricsTest, LineAndBranchAllConstructsSingleSeed) {
  const std::string sv = R"sv(
module top;
  logic [2:0] sel = 3'b000;
  logic [3:0] out_z = 4'd0;
  logic [3:0] out_x = 4'd0;
  logic       flag = 1'b0;
  logic [3:0] tern;
  int         acc = 0;

  assign tern = flag ? 4'hA : 4'h5;

  always_comb begin
    casez (sel)
      3'b1??: out_z = 4'd4;
      3'b01?: out_z = 4'd2;
      default: out_z = 4'd0;
    endcase
    casex (sel)
      3'b1xx: out_x = 4'd8;
      default: out_x = 4'd1;
    endcase
  end

  initial begin
    int i;
    int w;
    // Exercise both if and else
    if (flag) acc = 1;
    else      acc = 2;
    flag = 1'b1;
    #2;
    if (flag) acc = 3;
    else      acc = 4;

    // Exercise casez/casex arms + default
    sel = 3'b000; #2;
    sel = 3'b010; #2;
    sel = 3'b100; #2;

    // Exercise for, while, and repeat loop entry & exit branches
    for (i = 0; i < 3; i = i + 1) begin
      acc = acc + i;
    end
    w = 2;
    while (w > 0) begin
      w = w - 1;
    end
    repeat (2) begin
      acc = acc + 1;
    end
    $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db = RunCodeSimToDb("lb_single", "lb_single.sv", sv);
  const CodeCoverageReport& rep = db.code;

  bool found_if = false;
  bool found_casez = false;
  bool found_casex = false;
  bool found_ternary = false;
  bool found_for = false;
  bool found_while = false;
  bool found_repeat = false;

  for (const auto& br : rep.branches) {
    if (br.kind == "if") {
      found_if = true;
    } else if (br.kind == "casez") {
      found_casez = true;
      ASSERT_EQ(br.arms.size(), 3u);
      EXPECT_GT(br.arms[0].hits, 0u);
      EXPECT_GT(br.arms[1].hits, 0u);
      EXPECT_GT(br.arms[2].hits, 0u);
    } else if (br.kind == "casex") {
      found_casex = true;
      ASSERT_EQ(br.arms.size(), 2u);
      EXPECT_GT(br.arms[0].hits, 0u);
      EXPECT_GT(br.arms[1].hits, 0u);
    } else if (br.kind == "ternary") {
      found_ternary = true;
      ASSERT_EQ(br.arms.size(), 2u);
      EXPECT_GT(br.arms[0].hits, 0u);
      EXPECT_GT(br.arms[1].hits, 0u);
    } else if (br.kind == "for") {
      found_for = true;
      ASSERT_EQ(br.arms.size(), 2u);
      EXPECT_EQ(br.arms[0].label, "enter");
      EXPECT_EQ(br.arms[1].label, "exit");
      EXPECT_EQ(br.arms[0].hits, 3u);
      EXPECT_EQ(br.arms[1].hits, 1u);
    } else if (br.kind == "while") {
      found_while = true;
      ASSERT_EQ(br.arms.size(), 2u);
      EXPECT_EQ(br.arms[0].hits, 2u);
      EXPECT_EQ(br.arms[1].hits, 1u);
    } else if (br.kind == "repeat") {
      found_repeat = true;
      ASSERT_EQ(br.arms.size(), 2u);
      EXPECT_EQ(br.arms[0].hits, 1u);
      EXPECT_EQ(br.arms[1].hits, 1u);
    }
  }
  EXPECT_TRUE(found_if);
  EXPECT_TRUE(found_casez);
  EXPECT_TRUE(found_casex);
  EXPECT_TRUE(found_ternary);
  EXPECT_TRUE(found_for);
  EXPECT_TRUE(found_while);
  EXPECT_TRUE(found_repeat);
  EXPECT_GT(rep.line_summary.covered, 15u);
}

TEST(SvppCodeCovMetricsTest, LineAndBranchMultiInstancePerInstAndPerModule) {
  const std::string sv = R"sv(
module alu_unit(input logic sel, input logic [3:0] a, output logic [3:0] y);
  always_comb begin
    if (sel) begin
      y = a + 4'd1;
    end else begin
      y = a - 4'd1;
    end
  end
endmodule

module top;
  logic [3:0] a = 4'd5;
  logic [3:0] y0, y1;
  // u0 permanently takes true branch; u1 permanently takes false branch!
  alu_unit u0(.sel(1'b1), .a(a), .y(y0));
  alu_unit u1(.sel(1'b0), .a(a), .y(y1));
  initial begin
    #5 a = 4'd6;
    #5 $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db = RunCodeSimToDb("lb_hier", "lb_hier.sv", sv);
  const CodeCoverageReport& rep = db.code;

  // Verify strict per-instance attribution: u0 has 1/2 branch arms, u1 has the opposite 1/2!
  uint32_t u0_lines_cov = 0u;
  uint32_t u0_lines_tot = 0u;
  uint32_t u1_lines_cov = 0u;
  uint32_t u1_lines_tot = 0u;
  for (const auto& l : rep.lines) {
    if (l.scope == "top.u0") {
      ++u0_lines_tot;
      if (l.hits > 0u) {
        ++u0_lines_cov;
      }
    } else if (l.scope == "top.u1") {
      ++u1_lines_tot;
      if (l.hits > 0u) {
        ++u1_lines_cov;
      }
    }
  }
  EXPECT_EQ(u0_lines_tot, 3u);
  EXPECT_EQ(u0_lines_cov, 2u);  // if + then-assign (NOT else-assign!)
  EXPECT_EQ(u1_lines_tot, 3u);
  EXPECT_EQ(u1_lines_cov, 2u);  // if + else-assign (NOT then-assign!)

  // Per-module union rollup across u0 + u1 achieves 100% lines & 100% branches!
  const auto* mod = FindModule(rep, "alu_unit");
  ASSERT_NE(mod, nullptr);
  EXPECT_EQ(mod->instance_count, 2u);
  EXPECT_DOUBLE_EQ(mod->line_summary.pct, 100.0);
  EXPECT_DOUBLE_EQ(mod->branch_summary.pct, 100.0);
}

TEST(SvppCodeCovMetricsTest, LineAndBranchMultiSeedUcisMerge) {
  const std::string sv_prefix = R"sv(
module top;
  logic sel = 1'b0;
  logic [3:0] y = 4'd0;
  always_comb begin
    if (sel) y = 4'hF;
    else     y = 4'h1;
  end
  initial begin
)sv";
  const std::string sv1 = sv_prefix + "sel = 1'b1; #5; $finish; end endmodule\n";
  const std::string sv2 = sv_prefix + "sel = 1'b0; #5; $finish; end endmodule\n";

  const auto tmp = std::filesystem::temp_directory_path();
  const auto f1 = tmp / "svpp_lb_s1.xml";
  const auto f2 = tmp / "svpp_lb_s2.xml";
  const UnifiedCoverageDb d1 = RunCodeSimToDb("lb_s1", "lb_m.sv", sv1);
  const UnifiedCoverageDb d2 = RunCodeSimToDb("lb_s2", "lb_m.sv", sv2);
  ASSERT_TRUE(WriteUnifiedUcisXml(d1, f1.string()).has_value());
  ASSERT_TRUE(WriteUnifiedUcisXml(d2, f2.string()).has_value());

  auto m = MergeUnifiedUcisFiles({f1.string(), f2.string()});
  std::filesystem::remove(f1);
  std::filesystem::remove(f2);
  ASSERT_TRUE(m.has_value());
  EXPECT_DOUBLE_EQ(m->code.branch_summary.pct, 100.0);
  EXPECT_DOUBLE_EQ(m->code.line_summary.pct, 100.0);
}

TEST(SvppCodeCovMetricsTest, LineAndBranchExclusionWaiversAndRanking) {
  const std::string sv_prefix = R"sv(
module dbg_blk(input logic en, output logic o);
  always_comb begin
    if (en) o = 1'b1;
    else    o = 1'b0;
  end
endmodule
module top;
  logic [1:0] op = 2'd0;
  logic [3:0] y = 4'd0;
  logic       dbg_o;
  dbg_blk u_dbg(.en(1'b0), .o(dbg_o));
  always_comb begin
    case (op)
      2'd0: y = 4'd1;
      2'd1: y = 4'd2;
      2'd2: y = 4'd3;
      default: y = 4'd0;
    endcase
  end
  initial begin
)sv";
  const std::string sv1 = sv_prefix + "op = 2'd0; #2; op = 2'd1; #2; $finish; end endmodule\n";
  const std::string sv2 = sv_prefix + "op = 2'd2; #2; $finish; end endmodule\n";

  const UnifiedCoverageDb d1 = RunCodeSimToDb("lb_t1", "lbr.sv", sv1);
  const UnifiedCoverageDb d2 = RunCodeSimToDb("lb_t2", "lbr.sv", sv2);
  UnifiedCoverageDb d3 = d1;
  d3.test_name = "lb_t3_dup";

  ExclusionSet excl;
  excl.rules.push_back(ExclusionRule{
      .id = "W-DBG-INST",
      .kind = ExclusionKind::kInstance,
      .scope = "top.u_dbg",
      .target = "",
      .rationale = "Debug block tied off in functional sim",
      .author = "rtl_owner",
  });
  excl.rules.push_back(ExclusionRule{
      .id = "W-DEF-ARM",
      .kind = ExclusionKind::kBranch,
      .scope = "top",
      .target = "default",
      .rationale = "Default arm unreachable for 2-bit legal opcodes",
      .author = "rtl_owner",
  });

  const std::vector<UnifiedCoverageDb> list{d1, d2, d3};
  auto merged = MergeUnifiedUcis(list);
  ASSERT_TRUE(merged.has_value());
  const double before_br = merged->code.branch_summary.pct;
  const auto audit = ApplyExclusions(*merged, excl);
  EXPECT_GT(merged->code.branch_summary.pct, before_br);
  EXPECT_DOUBLE_EQ(merged->code.branch_summary.pct, 100.0);
  EXPECT_GT(audit.total_excluded_items, 2u);

  const auto rank = RankTestsByCoverage(list, RankingScope::kCodeOnly, &excl);
  EXPECT_EQ(rank.selected_count, 2u);
  EXPECT_EQ(rank.redundant_count, 1u);
}

// =============================================================================
// Metric 6: Condition Coverage & MC/DC Independence Pairs (4 Aggregation Modes)
// =============================================================================

TEST(SvppCodeCovMetricsTest, ConditionAndMcdcIndependencePairsSingleSeed) {
  // Part A: (1,1)->1, (1,0)->0, (0,0)->0 gives 100% Condition & Branch, but ONLY 50% MC/DC!
  const std::string sv_partial = R"sv(
module top;
  logic a = 1'b1;
  logic b = 1'b1;
  logic y = 1'b0;
  always_comb begin
    if (a && b) y = 1'b1;
    else        y = 1'b0;
  end
  initial begin
    a = 1'b1; b = 1'b1; #2;  // (1,1) -> 1
    a = 1'b1; b = 1'b0; #2;  // (1,0) -> 0  (proves b independent: holds a=1)
    a = 1'b0; b = 1'b0; #2;  // (0,0) -> 0  (does NOT prove a independent: b also changed!)
    $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db_partial = RunCodeSimToDb("mcdc_part", "mcdc_part.sv", sv_partial);
  ASSERT_EQ(db_partial.code.conditions.size(), 1u);
  const auto& c_part = db_partial.code.conditions[0];
  ASSERT_EQ(c_part.atoms.size(), 2u);
  // Both atoms hit true & false => 100% Condition coverage and 100% Branch coverage!
  EXPECT_DOUBLE_EQ(db_partial.code.branch_summary.pct, 100.0);
  EXPECT_DOUBLE_EQ(c_part.cond_pct, 100.0);
  // ONLY atom[1] (`b`) has an independence pair => MC/DC MUST be strictly 50%!
  EXPECT_FALSE(c_part.atoms[0].mcdc_covered);
  EXPECT_TRUE(c_part.atoms[1].mcdc_covered);
  EXPECT_DOUBLE_EQ(c_part.mcdc_pct, 50.0);

  // Part B: Adding (0,1)->0 proves `a` independent while holding `b=1` => 100% MC/DC!
  // Also test 3-atom compound decision `(a && b) || c`!
  const std::string sv_full = R"sv(
module top;
  logic a = 1'b0;
  logic b = 1'b0;
  logic c = 1'b0;
  logic y = 1'b0;
  always_comb begin
    if ((a && b) || c) y = 1'b1;
    else               y = 1'b0;
  end
  initial begin
    // Independence pairs for `(a && b) || c`:
    //   a: (1,1,0)->1 vs (0,1,0)->0  (b=1, c=0 held fixed)
    //   b: (1,1,0)->1 vs (1,0,0)->0  (a=1, c=0 held fixed)
    //   c: (0,1,0)->0 vs (0,1,1)->1  (a=0, b=1 held fixed)
    a = 1'b1; b = 1'b1; c = 1'b0; #2;
    a = 1'b0; b = 1'b1; c = 1'b0; #2;
    a = 1'b1; b = 1'b0; c = 1'b0; #2;
    a = 1'b0; b = 1'b1; c = 1'b1; #2;
    $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db_full = RunCodeSimToDb("mcdc_full", "mcdc_full.sv", sv_full);
  ASSERT_EQ(db_full.code.conditions.size(), 1u);
  const auto& c_full = db_full.code.conditions[0];
  ASSERT_EQ(c_full.atoms.size(), 3u);
  EXPECT_DOUBLE_EQ(c_full.cond_pct, 100.0);
  EXPECT_TRUE(c_full.atoms[0].mcdc_covered);
  EXPECT_TRUE(c_full.atoms[1].mcdc_covered);
  EXPECT_TRUE(c_full.atoms[2].mcdc_covered);
  EXPECT_DOUBLE_EQ(c_full.mcdc_pct, 100.0);
}

TEST(SvppCodeCovMetricsTest, ConditionAndMcdcMultiInstancePerModuleRollup) {
  const std::string sv = R"sv(
module guard_unit(input logic a, input logic b, output logic y);
  always_comb begin
    if (a && b) y = 1'b1;
    else        y = 1'b0;
  end
endmodule

module top;
  logic a0 = 1'b1, b0 = 1'b1, y0;
  logic a1 = 1'b0, b1 = 1'b1, y1;
  guard_unit u0(.a(a0), .b(b0), .y(y0));
  guard_unit u1(.a(a1), .b(b1), .y(y1));
  initial begin
    #2 b0 = 1'b0;  // u0 sees (1,1)->1 and (1,0)->0 (50% MC/DC); u1 sees (0,1)->0 (0% MC/DC)
    #2 $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db = RunCodeSimToDb("mcdc_hier", "mcdc_hier.sv", sv);
  ASSERT_EQ(db.code.conditions.size(), 2u);
  for (const auto& c : db.code.conditions) {
    if (c.scope == "top.u0") {
      EXPECT_DOUBLE_EQ(c.mcdc_pct, 50.0);
    } else if (c.scope == "top.u1") {
      EXPECT_DOUBLE_EQ(c.mcdc_pct, 0.0);
    }
  }
  const auto* mod = FindModule(db.code, "guard_unit");
  ASSERT_NE(mod, nullptr);
  EXPECT_EQ(mod->instance_count, 2u);
  EXPECT_DOUBLE_EQ(mod->condition_summary.pct, 100.0);
  EXPECT_DOUBLE_EQ(mod->mcdc_summary.pct, 100.0);
}

TEST(SvppCodeCovMetricsTest, ConditionAndMcdcMultiSeedUcisMergeUnlocksPairs) {
  const std::string sv_prefix = R"sv(
module top;
  logic a = 1'b0, b = 1'b0, y = 1'b0;
  always_comb begin
    if (a && b) y = 1'b1;
    else        y = 1'b0;
  end
  initial begin
)sv";
  // Seed 1: (1,1)->1 and (1,0)->0 => 50% MC/DC
  const std::string sv1 =
      sv_prefix + "a=1'b1; b=1'b1; #2; a=1'b1; b=1'b0; #2; $finish; end endmodule\n";
  // Seed 2: (0,1)->0 only => 0% MC/DC standalone, but unlocks `a`'s independence pair on merge!
  const std::string sv2 = sv_prefix + "a=1'b0; b=1'b1; #2; $finish; end endmodule\n";

  const auto tmp = std::filesystem::temp_directory_path();
  const auto f1 = tmp / "svpp_mcdc_s1.xml";
  const auto f2 = tmp / "svpp_mcdc_s2.xml";

  const UnifiedCoverageDb d1 = RunCodeSimToDb("mcdc_s1", "mc.sv", sv1);
  const UnifiedCoverageDb d2 = RunCodeSimToDb("mcdc_s2", "mc.sv", sv2);
  EXPECT_DOUBLE_EQ(d1.code.mcdc_summary.pct, 50.0);
  EXPECT_DOUBLE_EQ(d2.code.mcdc_summary.pct, 0.0);

  ASSERT_TRUE(WriteUnifiedUcisXml(d1, f1.string()).has_value());
  ASSERT_TRUE(WriteUnifiedUcisXml(d2, f2.string()).has_value());
  auto merged = MergeUnifiedUcisFiles({f1.string(), f2.string()});
  std::filesystem::remove(f1);
  std::filesystem::remove(f2);
  ASSERT_TRUE(merged.has_value()) << merged.error().Format();
  EXPECT_DOUBLE_EQ(merged->code.condition_summary.pct, 100.0);
  EXPECT_DOUBLE_EQ(merged->code.mcdc_summary.pct, 100.0);
}

TEST(SvppCodeCovMetricsTest, ConditionAndMcdcExclusionWaiversAndRanking) {
  const std::string sv_prefix = R"sv(
module top;
  logic a = 1'b0, b = 1'b0, err_ovr = 1'b0, y = 1'b0;
  always_comb begin
    if ((a && b) || err_ovr) y = 1'b1;
    else                     y = 1'b0;
  end
  initial begin
)sv";
  const std::string sv1 =
      sv_prefix + "a=1'b1; b=1'b1; #2; a=1'b1; b=1'b0; #2; $finish; end endmodule\n";
  const std::string sv2 = sv_prefix + "a=1'b0; b=1'b1; #2; $finish; end endmodule\n";

  const UnifiedCoverageDb d1 = RunCodeSimToDb("mc_t1", "mcr.sv", sv1);
  const UnifiedCoverageDb d2 = RunCodeSimToDb("mc_t2", "mcr.sv", sv2);
  UnifiedCoverageDb d3 = d1;
  d3.test_name = "mc_t3_dup";

  ExclusionSet excl;
  excl.rules.push_back(ExclusionRule{
      .id = "W-MCDC-OVR",
      .kind = ExclusionKind::kMcdc,
      .scope = "top",
      .target = "err_ovr",
      .rationale = "Test-mode err_ovr strapped low in silicon",
      .author = "safety_lead",
  });

  const std::vector<UnifiedCoverageDb> list{d1, d2, d3};
  auto merged = MergeUnifiedUcis(list);
  ASSERT_TRUE(merged.has_value());
  const auto audit = ApplyExclusions(*merged, excl);
  EXPECT_EQ(audit.total_excluded_items, 1u);
  EXPECT_DOUBLE_EQ(merged->code.mcdc_summary.pct, 100.0);

  // Greedy ranking MUST select BOTH mc_t1 and mc_t2 (mc_t2 unlocks `a`'s MC/DC pair!) and mark dup
  // redundant.
  const auto rank = RankTestsByCoverage(list, RankingScope::kCodeOnly, &excl);
  EXPECT_EQ(rank.selected_count, 2u);
  EXPECT_EQ(rank.redundant_count, 1u);
}

// =============================================================================
// Metric 7: 4-State Bit-Level Toggle & Automatic FSM Coverage (4 Aggregation Modes)
// =============================================================================

TEST(SvppCodeCovMetricsTest, Toggle4StateStrictVsExtendedAndFsmSingleSeed) {
  const std::string sv = R"sv(
module top;
  typedef enum logic [1:0] { S_IDLE = 2'd0, S_BUSY = 2'd1, S_ERR = 2'd2 } fsm_e;
  logic clk = 1'b0;
  logic rst_n = 1'b0;
  logic go = 1'b0;
  logic [1:0] xz_bus;
  logic [1:0] clean_bus = 2'b00;
  fsm_e state, next_state;

  always #5 clk = ~clk;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) state <= S_IDLE;
    else        state <= next_state;
  end
  always_comb begin
    next_state = state;
    case (state)
      S_IDLE: if (go) next_state = S_BUSY;
      S_BUSY: next_state = S_IDLE;
      S_ERR:  next_state = S_IDLE;
      default: next_state = S_IDLE;
    endcase
  end

  initial begin
    // xz_bus undergoes X->1, 1->X, X->Z, Z->0 (zero clean 0->1 or 1->0!)
    #1 xz_bus = 2'b11;
    #1 xz_bus = 2'bxx;
    #1 xz_bus = 2'bzz;
    #1 xz_bus = 2'b00;
    // clean_bus[0]: 0->1->0 (2/2), clean_bus[1]: 0->1 only (1/2)
    clean_bus = 2'b11;
    #1 clean_bus = 2'b10;
    #8 rst_n = 1'b1;
    go = 1'b1;
    @(posedge clk);  // S_IDLE -> S_BUSY
    #1 go = 1'b0;
    @(posedge clk);  // S_BUSY -> S_IDLE
    #2 $finish;
  end
endmodule
)sv";

  // 1. Strict 2-state toggle mode (default): X/Z edges MUST NOT count as 0->1 or 1->0!
  const UnifiedCoverageDb db_strict = RunCodeSimToDb(
      "tog_strict", "tog4.sv", sv, CodeCoverageOptions{.strict_2state_toggle = true});
  const auto* xz_s = FindToggle(db_strict.code, "top.xz_bus");
  ASSERT_NE(xz_s, nullptr);
  EXPECT_EQ(xz_s->covered_bins, 0u);
  EXPECT_EQ(xz_s->total_bins, 4u);
  EXPECT_DOUBLE_EQ(xz_s->pct, 0.0);
  // 4-state telemetry is STILL cleanly recorded without polluting rise_01/fall_10!
  EXPECT_EQ(xz_s->bits[0].rise_01, 0u);
  EXPECT_EQ(xz_s->bits[0].fall_10, 0u);
  EXPECT_GE(xz_s->bits[0].from_x, 1u);
  EXPECT_GE(xz_s->bits[0].to_x, 1u);
  EXPECT_GE(xz_s->bits[0].to_z, 1u);
  EXPECT_GE(xz_s->bits[0].from_z, 1u);

  const auto* cln = FindToggle(db_strict.code, "top.clean_bus");
  ASSERT_NE(cln, nullptr);
  EXPECT_EQ(cln->covered_bins, 3u);
  EXPECT_EQ(cln->total_bins, 4u);
  EXPECT_DOUBLE_EQ(cln->pct, 75.0);

  // 2. Extended 4-state toggle mode (`strict_2state_toggle = false`): X/Z bins tracked cleanly!
  const UnifiedCoverageDb db_4s =
      RunCodeSimToDb("tog_4s", "tog4.sv", sv, CodeCoverageOptions{.strict_2state_toggle = false});
  const auto* xz_4 = FindToggle(db_4s.code, "top.xz_bus");
  ASSERT_NE(xz_4, nullptr);
  EXPECT_EQ(xz_4->total_bins, 12u);   // 2 bits * 6 bins/bit
  EXPECT_EQ(xz_4->covered_bins, 8u);  // 4 X/Z transitions per bit * 2 bits (0->1 and 1->0 remain 0)
  EXPECT_EQ(xz_4->bits[0].rise_01, 0u);
  EXPECT_EQ(xz_4->bits[0].fall_10, 0u);

  // 3. Automatic FSM state & arc coverage
  const auto* fsm = FindFsm(db_strict.code, "top.state");
  ASSERT_NE(fsm, nullptr);
  EXPECT_EQ(fsm->covered_states, 2u);
  EXPECT_EQ(fsm->total_states, 3u);
  EXPECT_EQ(fsm->covered_transitions, 2u);
  EXPECT_EQ(fsm->total_transitions, 3u);
}

TEST(SvppCodeCovMetricsTest, ToggleAndFsmMultiInstancePerInstAndPerModule) {
  const std::string sv = R"sv(
module ctrl_fsm(input logic clk, input logic rst_n, input logic go, input logic pause,
                input logic [1:0] din, output logic [1:0] dout);
  typedef enum logic [1:0] { IDLE = 2'd0, RUN = 2'd1, PAUSE = 2'd2, DONE = 2'd3 } st_e;
  st_e state, next_state;
  assign dout = din;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) state <= IDLE;
    else        state <= next_state;
  end
  always_comb begin
    next_state = state;
    case (state)
      IDLE:  if (go) next_state = RUN;
      RUN:   if (pause) next_state = PAUSE; else next_state = DONE;
      PAUSE: next_state = DONE;
      DONE:  next_state = IDLE;
    endcase
  end
endmodule

module top;
  logic clk = 1'b0, rst_n = 1'b0;
  logic go0 = 1'b0, p0 = 1'b0;
  logic go1 = 1'b0, p1 = 1'b1;
  logic [1:0] d0 = 2'b00, o0;
  logic [1:0] d1 = 2'b00, o1;
  ctrl_fsm u0(.clk(clk), .rst_n(rst_n), .go(go0), .pause(p0), .din(d0), .dout(o0));
  ctrl_fsm u1(.clk(clk), .rst_n(rst_n), .go(go1), .pause(p1), .din(d1), .dout(o1));
  always #5 clk = ~clk;
  initial begin
    #12 rst_n = 1'b1;
    // u0: IDLE -> RUN -> DONE -> IDLE (skips PAUSE); toggles d0[0] 0->1->0
    // u1: IDLE -> RUN -> PAUSE -> DONE -> IDLE (skips RUN->DONE); toggles d1[1] 0->1->0
    go0 = 1'b1; go1 = 1'b1;
    d0 = 2'b01; d1 = 2'b10;
    @(posedge clk); #1 go0 = 1'b0; go1 = 1'b0; d0 = 2'b00; d1 = 2'b00;
    @(posedge clk);
    @(posedge clk);
    @(posedge clk);
    #2 $finish;
  end
endmodule
)sv";
  const UnifiedCoverageDb db = RunCodeSimToDb("tf_hier", "tf_hier.sv", sv);
  const auto* f0 = FindFsm(db.code, "top.u0.state");
  const auto* f1 = FindFsm(db.code, "top.u1.state");
  ASSERT_NE(f0, nullptr);
  ASSERT_NE(f1, nullptr);
  EXPECT_EQ(f0->covered_states, 3u);
  EXPECT_EQ(f0->total_states, 4u);
  EXPECT_EQ(f1->covered_states, 4u);
  EXPECT_EQ(f1->covered_transitions, 4u);
  EXPECT_EQ(f1->total_transitions, 5u);

  // Module-level union across u0 + u1 hits ALL 4 states (100%) and ALL 5 arcs (100%)!
  const auto* mod = FindModule(db.code, "ctrl_fsm");
  ASSERT_NE(mod, nullptr);
  EXPECT_EQ(mod->instance_count, 2u);
  EXPECT_DOUBLE_EQ(mod->fsm_state_summary.pct, 100.0);
  EXPECT_DOUBLE_EQ(mod->fsm_transition_summary.pct, 100.0);
}

TEST(SvppCodeCovMetricsTest, ToggleAndFsmMultiSeedUcisMerge) {
  const std::string sv_prefix = R"sv(
module top;
  typedef enum logic [1:0] { IDLE = 2'd0, RUN = 2'd1, PAUSE = 2'd2, DONE = 2'd3 } st_e;
  logic clk = 1'b0, rst_n = 1'b0, go = 1'b0, pause = 1'b0;
  logic [1:0] bus = 2'b00;
  st_e state, next_state;
  always #5 clk = ~clk;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) state <= IDLE;
    else        state <= next_state;
  end
  always_comb begin
    next_state = state;
    case (state)
      IDLE:  if (go) next_state = RUN;
      RUN:   if (pause) next_state = PAUSE; else next_state = DONE;
      PAUSE: next_state = DONE;
      DONE:  next_state = IDLE;
    endcase
  end
  initial begin
    #12 rst_n = 1'b1;
)sv";
  const std::string sv1 = sv_prefix +
                          "pause=0; go=1; bus=2'b01; @(posedge clk); #1 go=0; bus=2'b00; @(posedge "
                          "clk); @(posedge clk); #2 $finish; end endmodule\n";
  const std::string sv2 = sv_prefix +
                          "pause=1; go=1; bus=2'b10; @(posedge clk); #1 go=0; bus=2'b00; @(posedge "
                          "clk); @(posedge clk); @(posedge clk); #2 $finish; end endmodule\n";

  const auto tmp = std::filesystem::temp_directory_path();
  const auto f1 = tmp / "svpp_tf_s1.xml";
  const auto f2 = tmp / "svpp_tf_s2.xml";

  const UnifiedCoverageDb d1 = RunCodeSimToDb("tf_s1", "tf.sv", sv1);
  const UnifiedCoverageDb d2 = RunCodeSimToDb("tf_s2", "tf.sv", sv2);
  EXPECT_LT(d1.code.fsm_transition_summary.pct, 100.0);
  EXPECT_LT(d2.code.fsm_transition_summary.pct, 100.0);
  ASSERT_TRUE(WriteUnifiedUcisXml(d1, f1.string()).has_value());
  ASSERT_TRUE(WriteUnifiedUcisXml(d2, f2.string()).has_value());

  auto m = MergeUnifiedUcisFiles({f1.string(), f2.string()});
  std::filesystem::remove(f1);
  std::filesystem::remove(f2);
  ASSERT_TRUE(m.has_value());
  EXPECT_DOUBLE_EQ(m->code.fsm_state_summary.pct, 100.0);
  EXPECT_DOUBLE_EQ(m->code.fsm_transition_summary.pct, 100.0);
  const auto* mbus = FindToggle(m->code, "top.bus");
  ASSERT_NE(mbus, nullptr);
  EXPECT_DOUBLE_EQ(mbus->pct, 100.0);
}

TEST(SvppCodeCovMetricsTest, ToggleAndFsmExclusionWaiversAndRanking) {
  const std::string sv_prefix = R"sv(
module top;
  typedef enum logic [1:0] { IDLE = 2'd0, RUN = 2'd1, ERR = 2'd2 } st_e;
  logic clk = 1'b0, rst_n = 1'b0, go = 1'b0, inject_err = 1'b0;
  logic [1:0] data_bus = 2'b00;
  st_e state, next_state;
  always #5 clk = ~clk;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) state <= IDLE;
    else        state <= next_state;
  end
  always_comb begin
    next_state = state;
    case (state)
      IDLE: if (go) next_state = RUN;
      RUN:  if (inject_err) next_state = ERR; else next_state = IDLE;
      ERR:  next_state = IDLE;
      default: next_state = IDLE;
    endcase
  end
  initial begin
    #12 rst_n = 1'b1;
)sv";
  const std::string sv1 = sv_prefix +
                          "go=1; data_bus=2'b01; @(posedge clk); #1 go=0; data_bus=2'b00; "
                          "@(posedge clk); #2 $finish; end endmodule\n";
  const std::string sv2 = sv_prefix + "go=0; #10 $finish; end endmodule\n";

  UnifiedCoverageDb d1 = RunCodeSimToDb("tf_main", "tfr.sv", sv1);
  const UnifiedCoverageDb d2 = RunCodeSimToDb("tf_idle_only", "tfr.sv", sv2);

  ExclusionSet excl;
  excl.rules.push_back(ExclusionRule{
      .id = "W-TOG-B1",
      .kind = ExclusionKind::kToggle,
      .scope = "top",
      .target = "top.data_bus[1]",
      .rationale = "Upper data bit reserved for future parity",
      .author = "rtl_lead",
  });
  excl.rules.push_back(ExclusionRule{
      .id = "W-FSM-ERR",
      .kind = ExclusionKind::kFsmState,
      .scope = "top",
      .target = "ERR",
      .rationale = "Error state unreachable without fault injection",
      .author = "rtl_lead",
  });
  excl.rules.push_back(ExclusionRule{
      .id = "W-FSM-ARC1",
      .kind = ExclusionKind::kFsmTransition,
      .scope = "top",
      .target = "RUN->ERR",
      .rationale = "Fault injection arc waived in nominal suite",
      .author = "rtl_lead",
  });
  excl.rules.push_back(ExclusionRule{
      .id = "W-FSM-ARC2",
      .kind = ExclusionKind::kFsmTransition,
      .scope = "top",
      .target = "ERR->IDLE",
      .rationale = "Recovery from waived ERR state",
      .author = "rtl_lead",
  });

  const auto audit = ApplyExclusions(d1, excl);
  EXPECT_EQ(audit.total_excluded_items, 5u);  // 2 toggle directions + 1 FSM state + 2 FSM arcs
  const auto* dbus = FindToggle(d1.code, "top.data_bus");
  ASSERT_NE(dbus, nullptr);
  EXPECT_DOUBLE_EQ(dbus->pct, 100.0);
  EXPECT_DOUBLE_EQ(d1.code.fsm_state_summary.pct, 100.0);
  EXPECT_DOUBLE_EQ(d1.code.fsm_transition_summary.pct, 100.0);

  // Greedy ranking: tf_main covers everything tf_idle_only does -> tf_idle_only is redundant!
  const std::vector<UnifiedCoverageDb> list{d2, d1};
  const auto rank = RankTestsByCoverage(list, RankingScope::kCodeOnly, &excl);
  EXPECT_EQ(rank.selected_count, 1u);
  EXPECT_EQ(rank.redundant_count, 1u);
  ASSERT_EQ(rank.minimal_subset.size(), 1u);
  EXPECT_EQ(rank.minimal_subset[0], "tf_main");
  ASSERT_EQ(rank.redundant_tests.size(), 1u);
  EXPECT_EQ(rank.redundant_tests[0], "tf_idle_only");
}

TEST(SvppCodeCovMetricsTest, McdcTruthTableOrderInvarianceBeyond64Rows) {
  auto make_sv = [](const std::vector<uint32_t>& vectors) {
    std::string sv = R"sv(
module top;
  bit clk;
  logic [6:0] d;
  logic y;
  always @(posedge clk) begin
    if (d[0] && d[1] && d[2] && d[3] && d[4] && d[5] && d[6]) y = 1'b1;
    else y = 1'b0;
  end
  initial begin
)sv";
    for (const uint32_t v : vectors) {
      sv += "    d = 7'd" + std::to_string(v) + "; #1 clk = 1'b1; #1 clk = 1'b0;\n";
    }
    sv += "    $finish;\n  end\nendmodule\n";
    return sv;
  };

  // 65 distinct 7-bit vectors containing the all-ones witness (127) and all 7 single-bit
  // neighbors (126, 125, 123, 119, 111, 95, 63), placed in 3 different arrival orders.
  std::vector<uint32_t> base_vecs;
  for (uint32_t v = 0; v < 57u; ++v) {
    base_vecs.push_back(v);
  }
  const std::vector<uint32_t> witnesses = {127u, 126u, 125u, 123u, 119u, 111u, 95u, 63u};

  // Order 1: witnesses first, filler last.
  std::vector<uint32_t> order_early = witnesses;
  order_early.insert(order_early.end(), base_vecs.begin(), base_vecs.end());

  // Order 2: all-ones witness (127) very last (65th distinct row).
  std::vector<uint32_t> order_late = base_vecs;
  order_late.insert(order_late.end(), {126u, 125u, 123u, 119u, 111u, 95u, 63u, 127u});

  // Order 3: one single-bit neighbor (63) very last (65th distinct row).
  std::vector<uint32_t> order_neighbor_last = base_vecs;
  order_neighbor_last.insert(order_neighbor_last.end(),
                             {127u, 126u, 125u, 123u, 119u, 111u, 95u, 63u});

  for (const auto& vecs : {order_early, order_late, order_neighbor_last}) {
    ASSERT_EQ(vecs.size(), 65u);
    const UnifiedCoverageDb db = RunCodeSimToDb("mcdc_order", "mcdc65.sv", make_sv(vecs));
    ASSERT_EQ(db.code.conditions.size(), 1u);
    EXPECT_EQ(db.code.conditions[0].eval_rows.size(), 65u);
    EXPECT_EQ(db.code.conditions[0].covered_mcdc_atoms, 7u);
    EXPECT_EQ(db.code.conditions[0].total_mcdc_atoms, 7u);
    EXPECT_DOUBLE_EQ(db.code.mcdc_summary.pct, 100.0);
  }
}

}  // namespace
