/// @file svpp_sched_sva_ieee_test.cpp
/// @brief End-to-end IEEE 1800-2023 §4.4 Stratified Event Scheduler, §24 Program Blocks,
///        §16.4 Deferred Immediate Assertions, §16 Full SVA, and §17 Checkers + `bind` test suite.

#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

uint32_t CountOutcomes(const svpp::sim::RunResult& res, std::string_view label_substr,
                       svpp::sim::AssertionOutcome outcome) {
  uint32_t count = 0;
  for (const auto& ev : res.assertion_events) {
    if (ev.label.find(label_substr) != std::string::npos && ev.outcome == outcome) {
      ++count;
    }
  }
  return count;
}

TEST(SvppSchedSvaIeeeTest, ResetallOnlyBetweenDesignElements) {
  for (const auto* code :
       {"module top; `resetall\nendmodule",
        "module top; module child; endmodule\n`resetall\nendmodule",
        "module top; logic \\endmodule ;\n`resetall\nendmodule",
        "checker c; logic \\endchecker ;\n`resetall\nendchecker module top; endmodule",
        "package pkg; `resetall\nendpackage module top; endmodule",
        "interface bus; `resetall\nendinterface module top; endmodule",
        "`define RESET `resetall\nmodule top; `RESET\nendmodule",
        "`define ON\nmodule top;\n`ifdef ON\n`resetall\n`endif\nendmodule"}) {
    auto result = svpp::frontend::CompileString("illegal_reset.sv", code);
    ASSERT_FALSE(result.has_value()) << code;
    EXPECT_NE(result.error().Format().find("`resetall"), std::string::npos) << code;
  }
}

TEST(SvppSchedSvaIeeeTest, ResetallIgnoresInactiveTextAndMacroDefinitions) {
  auto result = svpp::frontend::CompileString("legal_reset.sv", R"sv(
`begin_keywords "1800-2005"
class C; int checker; endclass
`end_keywords
`resetall
`define SYS(a) $s``a
module first;
  initial `SYS(0000000);
  logic \macromodule ;
  // `resetall
  /* `resetall */
  `define LATER `resetall
  `ifdef OMITTED
    `resetall
  `endif
  initial $display("`resetall");
endmodule
`LATER
module top; first f(); endmodule
`resetall
)sv");
  ASSERT_TRUE(result.has_value()) << result.error().Format();
}

TEST(SvppSchedSvaIeeeTest, HierarchicalCoverageUsesAllInstancesOfNamedModule) {
  const auto design = svpp::frontend::CompileString("coverage_hierarchy.sv", R"sv(
    module leaf; bit flag; endmodule
    module child; bit [1:0] value; leaf sub(); endmodule
    module top;
      child u();
      child v();
      leaf sibling();
      initial begin
        $display("%0d,%0d,%0d,%0d", $coverage_get_max(23,11,"child"),
                 $coverage_get_max(23,11,$root.top.u), $coverage_get_max(23,10,"child"),
                 $coverage_control(3,23,11,"child"));
      end
    endmodule
  )sv");
  ASSERT_TRUE(design) << design.error().Format();
  svpp::sim::CodeCoverageCollector collector(*design);
  svpp::sim::Kernel kernel(*design);
  kernel.SetCodeCoverageCollector(&collector);
  const auto result = kernel.Run();
  ASSERT_TRUE(result) << result.error().Format();
  // Two toggle bins per bit. Hierarchical selection includes each child’s leaf.
  EXPECT_EQ(result->stdout_text, "12,6,8,1\n");
}

TEST(SvppSchedSvaIeeeTest, SequenceEventWakesAtEndpointAfterSampling) {
  auto design = svpp::frontend::CompileString("sequence_event.sv", R"sv(
    module top;
      bit clk, a, b, c, ready;
      sequence seq;
        @(posedge clk) a ##1 b ##1 c;
      endsequence
      initial @seq $display("direct=%0d", $time);
      initial begin
        fork
          begin @seq $display("early=%0d ready=%0d", $time, ready); end
          begin #3; @(seq) $display("late=%0d", $time); end
          begin
            a = 1;
            #2 clk = 1;
            #2 clk = 0; a = 0; b = 1;
            #2 clk = 1;
            #2 clk = 0; b = 0; c = 1;
            #2 clk = 1; ready <= 1; c <= 0;
            #2 clk = 0;
          end
        join
        $display("joined=%0d", $time);
      end
    endmodule
  )sv");
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    svpp::sim::Kernel kernel(*design, {.backend = backend});
    auto result = kernel.Run();
    ASSERT_TRUE(result.has_value()) << result.error().Format();
    EXPECT_NE(result->stdout_text.find("early=10 ready=1"), std::string::npos);
    EXPECT_NE(result->stdout_text.find("direct=10"), std::string::npos);
    EXPECT_NE(result->stdout_text.find("late=10"), std::string::npos);
    EXPECT_NE(result->stdout_text.find("joined=12"), std::string::npos);
    EXPECT_TRUE(result->assertion_events.empty());
  }
}

TEST(SvppSchedSvaIeeeTest, SequenceEventKeepsLaterEndpointsAndRearms) {
  auto design = svpp::frontend::CompileString("range_event.sv", R"sv(
    module top;
      bit clk, a, b;
      sequence seq(clock_in, x);
        @(posedge clock_in) a ##[1:3] x;
      endsequence
      initial begin
        a = 1;
        #1 clk = 1;
        #1 clk = 0; a = 0; b = 1;
        #1 clk = 1;
        #1 clk = 0; b = 0;
        #1 clk = 1;
        #1 clk = 0; b = 1;
        #1 clk = 1;
        #1 clk = 0;
      end
      always @(seq(clk, b)) $display("endpoint=%0d", $time);
      initial begin
        static bit enabled = 1;
        @(seq(clk, enabled)) $display("static=%0d", $time);
      end
    endmodule
  )sv");
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  auto result = kernel.Run();
  ASSERT_TRUE(result.has_value()) << result.error().Format();
  EXPECT_NE(result->stdout_text.find("static=3"), std::string::npos);
  EXPECT_NE(result->stdout_text.find("endpoint=3"), std::string::npos);
  EXPECT_NE(result->stdout_text.find("endpoint=7"), std::string::npos);
  EXPECT_EQ(result->stdout_text.find("endpoint=5"), std::string::npos);
  EXPECT_TRUE(result->assertion_events.empty());
}

TEST(SvppSchedSvaIeeeTest, SequenceEventRejectsMissingClockAndAutomaticArgument) {
  for (const auto* code :
       {"module top; bit a; sequence seq; a; endsequence initial @seq; endmodule",
        "module top; bit clk; sequence seq(x); @(posedge clk) x; endsequence "
        "initial begin automatic int x = 1; @(seq(x)); end endmodule",
        "module top; bit clk, a; sequence seq(x); @(posedge clk) x; endsequence "
        "initial begin automatic int a = 1; @(seq(a + 1)); end endmodule"}) {
    auto result = svpp::frontend::CompileString("bad_sequence_event.sv", code);
    ASSERT_FALSE(result.has_value()) << code;
    EXPECT_NE(result.error().Format().find("sequence event"), std::string::npos)
        << result.error().Format();
  }
}

TEST(SvppSchedSvaIeeeTest, NamedEventsOnlyWakeArmedWaiters) {
  auto design = svpp::frontend::CompileString("named_event.sv", R"sv(
    module top;
      event e;
      initial begin
        ->e;
        fork
          begin @e $display("woke=%0d", $time); end
          begin #5 ->e; end
        join
      end
    endmodule
  )sv");
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  auto result = kernel.Run();
  ASSERT_TRUE(result.has_value()) << result.error().Format();
  EXPECT_EQ(result->stdout_text, "woke=5\n");
}

TEST(SvppSchedSvaIeeeTest, FinalAssertionSamplesBeforeNbaAndReportsAfter) {
  auto design = svpp::frontend::CompileString("assert_final_sample.sv", R"sv(
    module top;
      bit value;
      initial begin
        value <= 1;
        early: assert final (value) else $display("reported=%0d", value);
        $display("active");
        #1;
        settled: assert final (value);
        #1;
      end
    endmodule
  )sv");
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  auto result = kernel.Run();
  ASSERT_TRUE(result.has_value()) << result.error().Format();
  EXPECT_EQ(CountOutcomes(*result, "early", svpp::sim::AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*result, "settled", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(result->stdout_text, "active\nreported=0\n");
}

// 1. IEEE 1800-2023 §4.4 Full Stratified Event Region Ordering
//    Preponed -> Active -> Inactive -> NBA -> Observed -> Reactive -> Re-Inactive
//             -> Re-NBA -> Postponed (`$strobe` / `$monitor` / `assert final`)
TEST(SvppSchedSvaIeeeTest, StratifiedRegionOrderingFullLoop) {
  constexpr std::string_view kSv = R"sv(
    program tb_prog(input logic nba_sig, output logic re_nba_sig);
      initial begin
        re_nba_sig = 1'b0;
        re_nba_sig <= 1'b1;
        $display("5_REACTIVE nba=%0d", nba_sig);
        #0;
        $display("6_RE_INACTIVE re_nba=%0d", re_nba_sig);
      end
    endprogram

    module top;
      logic nba_sig = 1'b0;
      logic re_nba_sig;
      logic [7:0] mon_v = 8'd1;

      tb_prog u_tb(.nba_sig(nba_sig), .re_nba_sig(re_nba_sig));

      always @(posedge nba_sig) begin
        $display("3_NBA_WAKE");
      end

      always @(posedge re_nba_sig) begin
        $display("7_RE_NBA_LOOPBACK");
      end

      initial begin
        $monitor("9_MONITOR v=%0d", mon_v);
        $strobe("8_STROBE v=%0d re_nba=%0d", mon_v, re_nba_sig);
        $display("1_ACTIVE");
        nba_sig <= 1'b1;
        obs_chk: assert #0 (1'b1) $display("4_OBSERVED_DEF0");
        fin_chk: assert final (1'b1) $display("8A_POSTPONED_FINAL");
        #0;
        $display("2_INACTIVE");
        mon_v = 8'd42;
        #10;
        mon_v = 8'd99;
        #10;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("stratified_regions.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const std::string& out = res->stdout_text;
  const size_t p1 = out.find("1_ACTIVE");
  const size_t p2 = out.find("2_INACTIVE");
  const size_t p3 = out.find("3_NBA_WAKE");
  const size_t p4 = out.find("4_OBSERVED_DEF0");
  const size_t p5 = out.find("5_REACTIVE nba=1");
  const size_t p6 = out.find("6_RE_INACTIVE re_nba=0");
  const size_t p7 = out.find("7_RE_NBA_LOOPBACK");
  const size_t p8a = out.find("8A_POSTPONED_FINAL");
  const size_t p8 = out.find("8_STROBE v=42 re_nba=1");
  const size_t p9 = out.find("9_MONITOR v=42");
  const size_t p9_next = out.find("9_MONITOR v=99");

  ASSERT_NE(p1, std::string::npos) << out;
  ASSERT_NE(p2, std::string::npos) << out;
  ASSERT_NE(p3, std::string::npos) << out;
  ASSERT_NE(p4, std::string::npos) << out;
  ASSERT_NE(p5, std::string::npos) << out;
  ASSERT_NE(p6, std::string::npos) << out;
  ASSERT_NE(p7, std::string::npos) << out;
  ASSERT_NE(p8a, std::string::npos) << out;
  ASSERT_NE(p8, std::string::npos) << out;
  ASSERT_NE(p9, std::string::npos) << out;
  ASSERT_NE(p9_next, std::string::npos) << out;

  EXPECT_LT(p1, p2) << out;
  EXPECT_LT(p2, p3) << out;
  EXPECT_LT(p3, p4) << out;
  EXPECT_LT(p4, p5) << out;
  EXPECT_LT(p5, p6) << out;
  EXPECT_LT(p6, p7) << out;
  EXPECT_LT(p7, p8a) << out;
  EXPECT_LT(p8a, p8) << out;
  EXPECT_LT(p8, p9) << out;
  EXPECT_LT(p9, p9_next) << out;
}

// 2. IEEE 1800-2023 §24 `program` Race-Free Design Observation, Reactive->Active
//    Loopback in Same Time Slot, and `$exit` Terminating Program Threads Cleanly
TEST(SvppSchedSvaIeeeTest, ProgramRaceFreeLoopbackAndExit) {
  constexpr std::string_view kSv = R"sv(
    program automatic tb_racefree(
      input logic clk,
      input logic [7:0] dut_q,
      input logic [7:0] comb_y,
      output logic [7:0] stim
    );
      int bg_ticks;
      initial begin
        stim = 8'd0;
        bg_ticks = 0;

        // Spawn background thread that `$exit` must cleanly kill!
        fork
          forever begin
            @(posedge clk);
            bg_ticks = bg_ticks + 1;
            $display("BG_TICK=%0d t=%0t", bg_ticks, $time);
          end
        join_none

        // Race-free observation: on posedge clk, DUT `always_ff` updates `dut_q <= dut_q + 1`
        // in NBA BEFORE Reactive runs, so program MUST observe the new post-NBA value!
        @(posedge clk);
        $display("PROG_OBS1 q=%0d t=%0t", dut_q, $time);

        // Reactive -> Active loopback in the EXACT SAME time slot!
        stim = 8'd7;
        #0;
        $display("LOOPBACK y=%0d t=%0t", comb_y, $time);

        @(posedge clk);
        $display("PROG_OBS2 q=%0d t=%0t", dut_q, $time);
        $exit;
        $display("UNREACHABLE_AFTER_EXIT");
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] dut_q = 8'd0;
      logic [7:0] stim;
      logic [7:0] comb_y;

      always #5 clk = ~clk;

      always_ff @(posedge clk) begin
        dut_q <= dut_q + 8'd1;
      end

      always_comb begin
        comb_y = stim + 8'd10;
      end

      tb_racefree u_tb(.clk(clk), .dut_q(dut_q), .comb_y(comb_y), .stim(stim));

      // Keep top alive briefly after `$exit` to verify program background thread stopped.
      initial begin
        #50;
        $display("TOP_DONE t=%0t", $time);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("program_racefree.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const std::string& out = res->stdout_text;
  // At t=5 (1st posedge): dut_q NBA 0->1 committed BEFORE Reactive!
  EXPECT_NE(out.find("PROG_OBS1 q=1 t=5"), std::string::npos) << out;
  // Loopback updated `comb_y = 7 + 10 = 17` at the SAME timestamp t=5!
  EXPECT_NE(out.find("LOOPBACK y=17 t=5"), std::string::npos) << out;
  // At t=15 (2nd posedge): dut_q NBA 1->2 committed BEFORE Reactive!
  EXPECT_NE(out.find("PROG_OBS2 q=2 t=15"), std::string::npos) << out;
  // `$exit` stopped execution immediately AND killed the `forever` background thread!
  EXPECT_EQ(out.find("UNREACHABLE_AFTER_EXIT"), std::string::npos) << out;
  EXPECT_EQ(out.find("BG_TICK=3"), std::string::npos) << out;
  EXPECT_NE(out.find("TOP_DONE t=50"), std::string::npos) << out;
}

// 3. IEEE 1800-2023 §16.4 Deferred Immediate Assertions (`assert #0`, `assert final`)
//    Glitch-flushing across delta cycles & Reactive loopback vs real failures
TEST(SvppSchedSvaIeeeTest, DeferredAssertionsGlitchFlushAndRealFail) {
  constexpr std::string_view kSv = R"sv(
    program fixer(input logic trig, output logic [7:0] fixed_b);
      initial begin
        fixed_b = 8'd0;
        @(posedge trig);
        // Fixes `fixed_b` during Reactive (AFTER Observed, BEFORE Postponed)!
        fixed_b = 8'd55;
      end
    endprogram

    module top;
      logic [7:0] a = 8'd0;
      logic [7:0] b = 8'd0;
      logic [7:0] c = 8'd0;
      logic trig = 1'b0;
      logic [7:0] fixed_b;

      fixer u_fix(.trig(trig), .fixed_b(fixed_b));

      // `b` lags `a` by 1 combinational delta cycle (creates a zero-time glitch!).
      assign b = a;

      always_comb begin
        // Glitch-immune: delta 1 sees `a != b`, delta 2 sees `a == b` and flushes delta 1!
        def0_glitch: assert #0 (a == b) else $display("GLITCH0_BAD");
        deff_glitch: assert final (a == b) else $display("GLITCHF_BAD");
        cov0_ok: cover #0 (a == 8'd7);
        covf_ok: cover final (a == 8'd7);
        asm0_ok: assume #0 (a == b);
        asmf_ok: assume final (a == b);
      end

      // Cross-region check: `c` changes in Active; `fixed_b` only catches up in Reactive!
      // Therefore `def0_cross` fails in Observed, while `deff_cross` is flushed & passes in Postponed!
      always_comb begin
        if (trig) begin
          def0_cross: assert #0 (c == fixed_b);
          deff_cross: assert final (c == fixed_b);
        end
      end

      initial begin
        #5;
        a = 8'd7;  // triggers glitch (delta 1: a=7,b=0 -> flushed -> delta 2: a=7,b=7)
        #5;
        // Real persistent mismatch on `c` vs `fixed_b` fixed in Reactive:
        c = 8'd55;
        trig = 1'b1;
        #5;
        // Real persistent failure in both Observed and Postponed:
        def0_real_fail: assert #0 (1'b0) else $display("REAL0_FAIL");
        deff_real_fail: assert final (1'b0) else $display("REALF_FAIL");
        #5;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("deferred_asserts.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  // Zero glitch failures on `def0_glitch` and `deff_glitch`!
  EXPECT_EQ(CountOutcomes(*res, "def0_glitch", svpp::sim::AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "deff_glitch", svpp::sim::AssertionOutcome::kFail), 0u);
  EXPECT_EQ(res->stdout_text.find("GLITCH0_BAD"), std::string::npos);
  EXPECT_EQ(res->stdout_text.find("GLITCHF_BAD"), std::string::npos);
  EXPECT_GE(CountOutcomes(*res, "def0_glitch", svpp::sim::AssertionOutcome::kPass), 2u);
  EXPECT_GE(CountOutcomes(*res, "deff_glitch", svpp::sim::AssertionOutcome::kPass), 2u);

  // `cov0_ok` & `covf_ok` covered when `a == 7`, and `asm0_ok` / `asmf_ok` never fail!
  EXPECT_GE(CountOutcomes(*res, "cov0_ok", svpp::sim::AssertionOutcome::kCover), 1u);
  EXPECT_GE(CountOutcomes(*res, "covf_ok", svpp::sim::AssertionOutcome::kCover), 1u);
  EXPECT_EQ(CountOutcomes(*res, "asm0_ok", svpp::sim::AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "asmf_ok", svpp::sim::AssertionOutcome::kFail), 0u);

  // Cross-region: `def0_cross` fires in Observed (before Reactive fixer), `deff_cross` survives to
  // Postponed after Reactive fixer updates `fixed_b` -> 0 failures on `deff_cross`!
  EXPECT_EQ(CountOutcomes(*res, "def0_cross", svpp::sim::AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "deff_cross", svpp::sim::AssertionOutcome::kFail), 0u);

  // Real persistent failures fire in Observed & Postponed respectively!
  EXPECT_EQ(CountOutcomes(*res, "def0_real_fail", svpp::sim::AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "deff_real_fail", svpp::sim::AssertionOutcome::kFail), 1u);
  EXPECT_NE(res->stdout_text.find("REAL0_FAIL"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("REALF_FAIL"), std::string::npos);
}

// 4. IEEE 1800-2023 §16.9 Unbounded Delays `##[m:$]` & Repetitions
//    `[*m:n]`, `[*m:$]`, `[->m]`, `[->m:n]`, `[=m]`, `[=m:n]`
TEST(SvppSchedSvaIeeeTest, SvaDelaysAndRepetitions) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic start_unb = 1'b0, done_unb = 1'b0;
      logic start_con = 1'b0, hold = 1'b0, fin_con = 1'b0;
      logic start_goto = 1'b0, pulse = 1'b0, tail_goto = 1'b0;
      logic start_nonc = 1'b0, npulse = 1'b0, tail_nonc = 1'b0;

      always #5 clk = ~clk;

      // 1. Truly unbounded `##[2:$]` (> 70 cycles later — proves no 64-cycle cap!)
      p_unbounded: assert property (@(posedge clk) start_unb |-> ##[2:$] done_unb);

      // 2. Consecutive repetition `[*2:3]` + unbounded `[*1:$]`
      p_consec: assert property (@(posedge clk) start_con |=> hold[*2:3] ##1 fin_con);

      // 3. Goto repetition `[->2]`: `tail_goto` MUST occur 1 cycle immediately after 2nd `pulse`!
      p_goto: assert property (@(posedge clk) start_goto |=> pulse[->2] ##1 tail_goto);

      // 4. Non-consecutive repetition `[=2]`: `tail_nonc` may occur after 0+ idle cycles after 2nd `npulse`!
      p_nonconsec: assert property (@(posedge clk) start_nonc |=> npulse[=2] ##1 tail_nonc);

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        tick();
        // Test 1: Unbounded `##[2:$]` matches 75 cycles later!
        start_unb = 1'b1;
        tick();
        start_unb = 1'b0;
        repeat (74) tick();
        done_unb = 1'b1;
        tick();
        done_unb = 1'b0;

        // Test 2a: Consecutive `[*2:3]` PASS (2 holds then fin_con)
        start_con = 1'b1; tick();
        start_con = 1'b0; hold = 1'b1; tick();
        hold = 1'b1; tick();
        hold = 1'b0; fin_con = 1'b1; tick();
        fin_con = 1'b0; tick();

        // Test 2b: Consecutive `[*2:3]` FAIL (only 1 hold)
        start_con = 1'b1; tick();
        start_con = 1'b0; hold = 1'b1; tick();
        hold = 1'b0; fin_con = 1'b1; tick();
        fin_con = 1'b0; tick();

        // Test 3a: Goto `[->2]` PASS (pulse, idle, pulse, immediately tail_goto)
        start_goto = 1'b1; tick();
        start_goto = 1'b0; pulse = 1'b1; tick();
        pulse = 1'b0; tick();
        pulse = 1'b1; tick();
        pulse = 1'b0; tail_goto = 1'b1; tick();
        tail_goto = 1'b0; tick();

        // Test 3b: Goto `[->2]` FAIL (idle cycle between 2nd pulse and tail_goto!)
        start_goto = 1'b1; tick();
        start_goto = 1'b0; pulse = 1'b1; tick();
        pulse = 1'b1; tick();
        pulse = 1'b0; tail_goto = 1'b0; tick();  // missed immediately-after-2nd-pulse!
        tail_goto = 1'b1; tick();
        tail_goto = 1'b0; tick();

        // Test 4a: Non-consecutive `[=2]` PASS (idle cycle after 2nd npulse is ALLOWED!)
        start_nonc = 1'b1; tick();
        start_nonc = 1'b0; npulse = 1'b1; tick();
        npulse = 1'b0; tick();
        npulse = 1'b1; tick();
        npulse = 1'b0; tick();  // extra idle cycle while count stays 2!
        tail_nonc = 1'b1; tick();
        tail_nonc = 1'b0; tick();

        // Test 4b: Non-consecutive `[=2]` FAIL (3rd npulse before tail_nonc kills count==2!)
        start_nonc = 1'b1; tick();
        start_nonc = 1'b0; npulse = 1'b1; tick();
        npulse = 1'b1; tick();
        npulse = 1'b1; tick();  // 3rd npulse exceeds [=2]!
        npulse = 1'b0; tail_nonc = 1'b1; tick();
        tail_nonc = 1'b0; tick();

        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_delays_reps.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_EQ(CountOutcomes(*res, "p_unbounded", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_unbounded", svpp::sim::AssertionOutcome::kFail), 0u);

  EXPECT_EQ(CountOutcomes(*res, "p_consec", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_consec", svpp::sim::AssertionOutcome::kFail), 1u);

  EXPECT_EQ(CountOutcomes(*res, "p_goto", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_goto", svpp::sim::AssertionOutcome::kFail), 1u);

  EXPECT_EQ(CountOutcomes(*res, "p_nonconsec", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_nonconsec", svpp::sim::AssertionOutcome::kFail), 1u);
}

// 5. IEEE 1800-2023 §16.9.5-10 Sequence Composition (`throughout`, `intersect`,
//    `within`, `and`, `or`) & Sequence Local Variables
TEST(SvppSchedSvaIeeeTest, SvaCompositionAndLocalVariables) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic en = 1'b0, t_req = 1'b0, t_ack = 1'b0;
      logic i_go = 1'b0, i_a = 1'b0, i_b = 1'b0, i_c = 1'b0, i_d = 1'b0;
      logic w_go = 1'b0, w_s = 1'b0, w_e = 1'b0, w_m1 = 1'b0, w_m2 = 1'b0;
      logic ao_go = 1'b0, ao_a = 1'b0, ao_b = 1'b0;
      logic req = 1'b0, resp = 1'b0;
      logic [7:0] data = 8'd0, rdata = 8'd0;

      always #5 clk = ~clk;

      // 1. `throughout`
      p_throughout: assert property (@(posedge clk)
        t_req |-> (en throughout (t_req ##2 t_ack)));

      // 2. `intersect` (must finish on EXACT same cycle!)
      p_intersect: assert property (@(posedge clk)
        i_go |-> ((i_a ##[1:3] i_b) intersect (i_c ##2 i_d)));

      // 3. `within` (`w_m1 ##1 w_m2` wholly contained in `w_s ##[2:4] w_e`)
      p_within: assert property (@(posedge clk)
        w_go |-> ((w_m1 ##1 w_m2) within (w_s ##[2:4] w_e)));

      // 4. Sequence `and` & `or`
      p_seq_and_or: assert property (@(posedge clk)
        ao_go |-> ((##1 ao_a) and (##2 ao_b)) or (##1 (ao_a && ao_b)));

      // 5. Sequence local variables (back-to-back pipelined data integrity!)
      sequence s_pipe;
        int v;
        (req, v = data) ##2 (resp && rdata == v);
      endsequence

      p_local_var: assert property (@(posedge clk) req |-> s_pipe);

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        tick();
        // 1a. `throughout` PASS: en stays 1 across all 3 cycles
        en = 1'b1; t_req = 1'b1; tick();
        t_req = 1'b0; tick();
        t_ack = 1'b1; tick();
        en = 1'b0; t_ack = 1'b0; tick();

        // 1b. `throughout` FAIL: en drops in middle cycle!
        en = 1'b1; t_req = 1'b1; tick();
        t_req = 1'b0; en = 1'b0; tick();
        en = 1'b1; t_ack = 1'b1; tick();
        en = 1'b0; t_ack = 1'b0; tick();

        // 2a. `intersect` PASS: both finish at +2
        i_go = 1'b1; i_a = 1'b1; i_c = 1'b1; tick();
        i_go = 1'b0; i_a = 1'b0; i_c = 1'b0; tick();
        i_b = 1'b1; i_d = 1'b1; tick();
        i_b = 1'b0; i_d = 1'b0; tick();

        // 2b. `intersect` FAIL: i_b at +1, i_d at +2 (different end ticks!)
        i_go = 1'b1; i_a = 1'b1; i_c = 1'b1; tick();
        i_go = 1'b0; i_a = 1'b0; i_c = 1'b0; i_b = 1'b1; tick();
        i_b = 1'b0; i_d = 1'b1; tick();
        i_d = 1'b0; tick();

        // 3a. `within` PASS: w_m1 at +1, w_m2 at +2 inside [0..3]
        w_go = 1'b1; w_s = 1'b1; tick();
        w_go = 1'b0; w_s = 1'b0; w_m1 = 1'b1; tick();
        w_m1 = 1'b0; w_m2 = 1'b1; tick();
        w_m2 = 1'b0; w_e = 1'b1; tick();
        w_e = 1'b0; tick();

        // 3b. `within` FAIL: w_m2 never occurs inside window
        w_go = 1'b1; w_s = 1'b1; tick();
        w_go = 1'b0; w_s = 1'b0; w_m1 = 1'b1; tick();
        w_m1 = 1'b0; w_e = 1'b1; tick();
        w_e = 1'b0; tick();

        // 4. Sequence `and` & `or` PASS (via `and` at +1 and +2)
        ao_go = 1'b1; tick();
        ao_go = 1'b0; ao_a = 1'b1; tick();
        ao_a = 1'b0; ao_b = 1'b1; tick();
        ao_b = 1'b0; tick();

        // 5. Sequence local variables: 2 overlapping PASSes + 1 corrupted FAIL
        req = 1'b1; data = 8'hA1; tick();
        req = 1'b1; data = 8'hB2; tick();
        req = 1'b1; data = 8'hC3; resp = 1'b1; rdata = 8'hA1; tick();  // txn1 PASS!
        req = 1'b0; resp = 1'b1; rdata = 8'hB2; tick();                // txn2 PASS!
        resp = 1'b1; rdata = 8'hFF; tick();                            // txn3 FAIL (expected C3)!
        resp = 1'b0; tick();

        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_comp_locals.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_EQ(CountOutcomes(*res, "p_throughout", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_throughout", svpp::sim::AssertionOutcome::kFail), 1u);

  EXPECT_EQ(CountOutcomes(*res, "p_intersect", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_intersect", svpp::sim::AssertionOutcome::kFail), 1u);

  EXPECT_EQ(CountOutcomes(*res, "p_within", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_within", svpp::sim::AssertionOutcome::kFail), 1u);

  EXPECT_EQ(CountOutcomes(*res, "p_seq_and_or", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_seq_and_or", svpp::sim::AssertionOutcome::kFail), 0u);

  EXPECT_EQ(CountOutcomes(*res, "p_local_var", svpp::sim::AssertionOutcome::kPass), 2u);
  EXPECT_EQ(CountOutcomes(*res, "p_local_var", svpp::sim::AssertionOutcome::kFail), 1u);
}

// 6. IEEE 1800-2023 §16.12.1 & §16.12.11 True Async `disable iff`,
//    `accept_on`, `reject_on`, `sync_accept_on`, `sync_reject_on`
TEST(SvppSchedSvaIeeeTest, SvaAsyncDisableAndAbortOperators) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b0;
      logic req = 1'b0, ack = 1'b0;
      logic a_clr = 1'b0, a_err = 1'b0;
      logic s_clr = 1'b0, s_err = 1'b0;

      always #5 clk = ~clk;

      // 1. True async `disable iff`: async pulse BETWEEN clock edges MUST clear in-flight thread!
      p_async_dis: assert property (@(posedge clk) disable iff (rst)
        req |-> ##2 ack);

      // 2. Async `accept_on` & `reject_on` (trigger immediately on async pulse!)
      p_async_acc: assert property (@(posedge clk)
        accept_on (a_clr) (req |-> ##3 ack));
      p_async_rej: assert property (@(posedge clk)
        reject_on (a_err) (req |-> ##3 ack));

      // 3. Sync `sync_accept_on` & `sync_reject_on` (IGNORE async pulses between clocks!)
      p_sync_acc: assert property (@(posedge clk)
        sync_accept_on (s_clr) (req |-> ##3 ack));
      p_sync_rej: assert property (@(posedge clk)
        sync_reject_on (s_err) (req |-> ##3 ack));

      initial begin
        // Cycle 1 (t=5): start in-flight attempts on all 5 assertions (`ack` stays 0!)
        #2; req = 1'b1;
        @(posedge clk);  // t=5: attempts spawned!
        #1; req = 1'b0;

        // Async pulses strictly BETWEEN t=5 and t=15!
        #1;  // t=7
        rst = 1'b1;
        a_clr = 1'b1;
        a_err = 1'b1;
        s_clr = 1'b1;  // MUST be ignored by sync_accept_on!
        s_err = 1'b1;  // MUST be ignored by sync_reject_on!
        #1;  // t=8: clear all pulses BEFORE next posedge clk at t=15!
        rst = 1'b0;
        a_clr = 1'b0;
        a_err = 1'b0;
        s_clr = 1'b0;
        s_err = 1'b0;

        // Let t=15, t=25 pass; on t=25 assert `s_clr` & `s_err` synchronously across t=25!
        @(posedge clk);  // t=15
        #2;
        s_clr = 1'b1;
        s_err = 1'b1;
        @(posedge clk);  // t=25: sync_accept_on passes, sync_reject_on fails!
        #2;
        s_clr = 1'b0;
        s_err = 1'b0;
        @(posedge clk);  // t=35
        #2;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_async_abort.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  // `p_async_dis` was asynchronously disabled at t=7 (0 failures!).
  EXPECT_EQ(CountOutcomes(*res, "p_async_dis", svpp::sim::AssertionOutcome::kDisabled), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_async_dis", svpp::sim::AssertionOutcome::kFail), 0u);

  // `p_async_acc` passed asynchronously at t=7; `p_async_rej` failed asynchronously at t=7!
  EXPECT_EQ(CountOutcomes(*res, "p_async_acc", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_async_acc", svpp::sim::AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "p_async_rej", svpp::sim::AssertionOutcome::kFail), 1u);

  // Verify the async events occurred at t=7 (NOT delayed to t=15!).
  bool found_dis_t7 = false;
  bool found_acc_t7 = false;
  bool found_rej_t7 = false;
  bool found_sacc_t25 = false;
  bool found_srej_t25 = false;
  for (const auto& ev : res->assertion_events) {
    if (ev.label.find("p_async_dis") != std::string::npos &&
        ev.outcome == svpp::sim::AssertionOutcome::kDisabled && ev.time == 7u) {
      found_dis_t7 = true;
    }
    if (ev.label.find("p_async_acc") != std::string::npos &&
        ev.outcome == svpp::sim::AssertionOutcome::kPass && ev.time == 7u) {
      found_acc_t7 = true;
    }
    if (ev.label.find("p_async_rej") != std::string::npos &&
        ev.outcome == svpp::sim::AssertionOutcome::kFail && ev.time == 7u) {
      found_rej_t7 = true;
    }
    if (ev.label.find("p_sync_acc") != std::string::npos &&
        ev.outcome == svpp::sim::AssertionOutcome::kPass && ev.time == 25u) {
      found_sacc_t25 = true;
    }
    if (ev.label.find("p_sync_rej") != std::string::npos &&
        ev.outcome == svpp::sim::AssertionOutcome::kFail && ev.time == 25u) {
      found_srej_t25 = true;
    }
  }
  EXPECT_TRUE(found_dis_t7);
  EXPECT_TRUE(found_acc_t7);
  EXPECT_TRUE(found_rej_t7);
  EXPECT_TRUE(found_sacc_t25);
  EXPECT_TRUE(found_srej_t25);
}

// 7. IEEE 1800-2023 §16.9.3 & §20.9 Sampled Value & Bit-Vector System Functions
//    `$past(x, 2)`, `$past(x, 1, en)`, `$rose`, `$fell`, `$stable`, `$changed`,
//    `$onehot`, `$onehot0`, `$countones`, `$isunknown` in BOTH SVA & Procedural RTL
TEST(SvppSchedSvaIeeeTest, SvaAndProceduralSampledAndBitFuncs) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic sig = 1'b0;
      logic en = 1'b0;
      logic chk_p2 = 1'b0;
      logic [7:0] d = 8'd0;
      logic [3:0] bv = 4'b0000;
      int proc_rose = 0, proc_fell = 0, proc_changed = 0, proc_stable = 0;
      logic [7:0] proc_past2 = 8'd0;
      logic [7:0] proc_past_en = 8'd0;

      always #5 clk = ~clk;

      // SVA usage of `$past(d, 2)`, `$changed`, `$stable`, `$onehot`, `$onehot0`, `$countones`, `$isunknown`
      p_past2: assert property (@(posedge clk) chk_p2 |-> ($past(d, 2) == 8'd10));
      p_changed: assert property (@(posedge clk) (d == 8'd20) |-> $changed(d));
      p_bitvec: assert property (@(posedge clk) (d == 8'd20) |-> ($onehot(bv) && $onehot0(bv) && ($countones(bv) == 1) && !$isunknown(bv)));

      // Procedural RTL usage of `$rose`, `$fell`, `$stable`, `$changed`, `$past`!
      always @(posedge clk) begin
        if ($rose(sig)) proc_rose <= proc_rose + 1;
        if ($fell(sig)) proc_fell <= proc_fell + 1;
        if ($changed(d)) proc_changed <= proc_changed + 1;
        if ($stable(d)) proc_stable <= proc_stable + 1;
        if (chk_p2) begin
          proc_past2 <= $past(d, 2);
          proc_past_en <= $past(d, 1, en);
        end
      end

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // Procedural bit-vector checks including X/Z `$isunknown`
        bv = 4'b0000;
        $display("BV0 oh=%0d oh0=%0d cnt=%0d unk=%0d", $onehot(bv), $onehot0(bv), $countones(bv), $isunknown(bv));
        bv = 4'b0100;
        $display("BV1 oh=%0d oh0=%0d cnt=%0d unk=%0d", $onehot(bv), $onehot0(bv), $countones(bv), $isunknown(bv));
        bv = 4'b1010;
        $display("BV2 oh=%0d oh0=%0d cnt=%0d unk=%0d", $onehot(bv), $onehot0(bv), $countones(bv), $isunknown(bv));
        bv = 4'b01x0;
        $display("BVX oh=%0d oh0=%0d cnt=%0d unk=%0d", $onehot(bv), $onehot0(bv), $countones(bv), $isunknown(bv));
        bv = 4'b00z0;
        $display("BVZ unk=%0d", $isunknown(bv));

        bv = 4'b0010;
        d = 8'd10; en = 1'b1; sig = 1'b0; chk_p2 = 1'b0; tick();  // tick 1: d=10 (en=1)
        d = 8'd20; en = 1'b0; sig = 1'b1; chk_p2 = 1'b0; tick();  // tick 2: d=20 (en=0), sig rose
        d = 8'd30; en = 1'b0; sig = 1'b0; chk_p2 = 1'b1; tick();  // tick 3: d=30, $past(d,2)==10, $past(d,1,en)==10, sig fell
        d = 8'd30; chk_p2 = 1'b0; tick();                          // tick 4: d stable (30==30)
        tick();
        $display("PROC r=%0d f=%0d chg=%0d stb=%0d p2=%0d pen=%0d",
                 proc_rose, proc_fell, proc_changed, proc_stable, proc_past2, proc_past_en);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sampled_bitvec.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const std::string& out = res->stdout_text;
  EXPECT_NE(out.find("BV0 oh=0 oh0=1 cnt=0 unk=0"), std::string::npos) << out;
  EXPECT_NE(out.find("BV1 oh=1 oh0=1 cnt=1 unk=0"), std::string::npos) << out;
  EXPECT_NE(out.find("BV2 oh=0 oh0=0 cnt=2 unk=0"), std::string::npos) << out;
  EXPECT_NE(out.find("BVX oh=1 oh0=1 cnt=1 unk=1"), std::string::npos) << out;
  EXPECT_NE(out.find("BVZ unk=1"), std::string::npos) << out;
  EXPECT_NE(out.find("PROC r=1 f=1"), std::string::npos) << out;
  EXPECT_NE(out.find("p2=10 pen=10"), std::string::npos) << out;

  EXPECT_GE(CountOutcomes(*res, "p_past2", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_past2", svpp::sim::AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "p_changed", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_changed", svpp::sim::AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "p_bitvec", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_bitvec", svpp::sim::AssertionOutcome::kFail), 0u);
}

// 8. IEEE 1800-2023 §16.12.10 & §16.12.13 Liveness / Temporal Operators
//    `always`, `s_eventually`, `eventually [m:n]`, `until`, `s_until`,
//    `until_with`, `s_until_with` (including end-of-sim strong failures!)
TEST(SvppSchedSvaIeeeTest, SvaLivenessAndTemporalOperators) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic safe_sig = 1'b1;
      logic req_pass = 1'b0, ack_pass = 1'b0;
      logic req_fail = 1'b0, ack_never = 1'b0;
      logic ev_go = 1'b0, ev_hit = 1'b0;
      logic u_go = 1'b0, u_busy = 1'b0, u_done = 1'b0;
      logic uw_go = 1'b0, uw_busy = 1'b0, uw_done = 1'b0;
      logic su_pend = 1'b0, su_hold = 1'b1, su_never = 1'b0;

      always #5 clk = ~clk;

      // 1. `always` invariant (weak: passes cleanly when never violated)
      p_always_ok: assert property (@(posedge clk) always safe_sig);

      // 2. `s_eventually`: PASS when ack_pass arrives, FAIL at end-of-sim when ack_never stays 0!
      p_sev_pass: assert property (@(posedge clk) req_pass |-> s_eventually ack_pass);
      p_sev_fail: assert property (@(posedge clk) req_fail |-> s_eventually ack_never);

      // 3. Bounded `eventually [1:3]`
      p_ev_bounded: assert property (@(posedge clk) ev_go |-> eventually [1:3] ev_hit);

      // 4. `until` (non-overlapping: u_busy may drop on u_done tick) & `until_with` (overlapping!)
      p_until_pass: assert property (@(posedge clk) u_go |-> (u_busy until u_done));
      p_until_with_fail: assert property (@(posedge clk) uw_go |-> (uw_busy until_with uw_done));

      // 5. Weak `until` vs Strong `s_until` & `s_until_with` unresolved at `$finish`!
      p_weak_until_eos: assert property (@(posedge clk) su_pend |-> (su_hold until su_never));
      p_strong_until_eos: assert property (@(posedge clk) su_pend |-> (su_hold s_until su_never));
      p_strong_uw_eos: assert property (@(posedge clk) su_pend |-> (su_hold s_until_with su_never));

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        tick();
        // Trigger s_eventually PASS and FAIL
        req_pass = 1'b1; req_fail = 1'b1; tick();
        req_pass = 1'b0; req_fail = 1'b0; tick();
        tick();
        ack_pass = 1'b1; tick();
        ack_pass = 1'b0; tick();

        // Trigger bounded `eventually [1:3]` PASS (hits at +2) then FAIL (misses 1..3)
        ev_go = 1'b1; tick();
        ev_go = 1'b0; tick();
        ev_hit = 1'b1; tick();
        ev_hit = 1'b0; tick();
        ev_go = 1'b1; tick();
        ev_go = 1'b0; tick(); tick(); tick(); tick();

        // Trigger non-overlapping `until` PASS (u_busy=0 on u_done=1 tick -> valid!)
        u_go = 1'b1; u_busy = 1'b1; tick();
        u_go = 1'b0; u_busy = 1'b1; tick();
        u_busy = 1'b0; u_done = 1'b1; tick();
        u_done = 1'b0; tick();

        // Trigger overlapping `until_with` FAIL (uw_busy=0 on uw_done=1 tick -> MUST fail!)
        uw_go = 1'b1; uw_busy = 1'b1; tick();
        uw_go = 1'b0; uw_busy = 1'b0; uw_done = 1'b1; tick();
        uw_done = 1'b0; tick();

        // Trigger unresolved weak `until` vs strong `s_until` / `s_until_with` before `$finish`!
        su_pend = 1'b1; su_hold = 1'b1; tick();
        su_pend = 1'b0; tick();
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_liveness.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_EQ(CountOutcomes(*res, "p_always_ok", svpp::sim::AssertionOutcome::kFail), 0u);

  EXPECT_EQ(CountOutcomes(*res, "p_sev_pass", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_sev_pass", svpp::sim::AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "p_sev_fail", svpp::sim::AssertionOutcome::kFail), 1u);

  EXPECT_EQ(CountOutcomes(*res, "p_ev_bounded", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_ev_bounded", svpp::sim::AssertionOutcome::kFail), 1u);

  EXPECT_EQ(CountOutcomes(*res, "p_until_pass", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_until_pass", svpp::sim::AssertionOutcome::kFail), 0u);

  EXPECT_EQ(CountOutcomes(*res, "p_until_with_fail", svpp::sim::AssertionOutcome::kFail), 1u);

  // Weak `until` does NOT fail at end-of-sim; strong `s_until` & `s_until_with` MUST fail!
  EXPECT_EQ(CountOutcomes(*res, "p_weak_until_eos", svpp::sim::AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "p_strong_until_eos", svpp::sim::AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_strong_uw_eos", svpp::sim::AssertionOutcome::kFail), 1u);
}

// 9. IEEE 1800-2023 §17 `checker ... endchecker` Direct Instantiation & `bind`
TEST(SvppSchedSvaIeeeTest, CheckerDirectAndBindAttachment) {
  constexpr std::string_view kSv = R"sv(
    checker proto_chk(clk, rst_n, req, ack, untyped data);
      property p_hs;
        @(posedge clk) disable iff (!rst_n)
          req |-> ##[1:2] (ack && (data != 8'h00));
      endproperty
      a_hs: assert property (p_hs);
      c_req: cover property (@(posedge clk) disable iff (!rst_n) req);
    endchecker

    module dut(
      input logic clk,
      input logic rst_n,
      input logic req,
      input logic ack,
      input logic [7:0] data
    );
    endmodule

    bind dut proto_chk u_bound_chk(.clk(clk), .rst_n(rst_n), .req(req), .ack(ack), .data(data));

    module top;
      logic clk = 1'b0;
      logic rst_n = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      logic [7:0] data = 8'h00;

      always #5 clk = ~clk;

      dut u_dut(.clk(clk), .rst_n(rst_n), .req(req), .ack(ack), .data(data));
      proto_chk u_direct_chk(clk, rst_n, req, ack, data);

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        rst_n = 1'b0;
        tick();
        rst_n = 1'b1;
        tick();

        // Transaction 1: PASS (ack arrives 1 cycle later with non-zero 8-bit data 8'h5A!)
        req = 1'b1; tick();
        req = 1'b0; ack = 1'b1; data = 8'h5A; tick();
        ack = 1'b0; data = 8'h00; tick();

        // Transaction 2: FAIL (ack never arrives within 2 cycles!)
        req = 1'b1; tick();
        req = 1'b0; tick(); tick(); tick();

        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("checker_bind.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  // Bound checker (`top.u_dut.u_bound_chk`) fired 1 pass, 1 fail, and 2 covers!
  EXPECT_EQ(CountOutcomes(*res, "u_bound_chk.a_hs", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "u_bound_chk.a_hs", svpp::sim::AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "u_bound_chk.c_req", svpp::sim::AssertionOutcome::kCover), 2u);

  // Direct checker (`top.u_direct_chk`) ALSO fired 1 pass, 1 fail, and 2 covers!
  EXPECT_EQ(CountOutcomes(*res, "u_direct_chk.a_hs", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "u_direct_chk.a_hs", svpp::sim::AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "u_direct_chk.c_req", svpp::sim::AssertionOutcome::kCover), 2u);
}

// 10. ASan Regression: Re-entrant SVA Action Block Writing `disable iff` Signal
//     While Multiple In-Flight Attempts Exist (Zero UAF / Iterator Invalidation)
TEST(SvppSchedSvaIeeeTest, SvaReentrantActionBlockMutatingDisableIffAsanSafe) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      logic err = 1'b0;

      always #5 clk = ~clk;

      // Fail action block directly writes `rst = 1'b1` (which is in `sva_by_async_abort`!)
      // while a second overlapping in-flight attempt is still live!
      p_reentrant_tick: assert property (@(posedge clk) disable iff (rst)
        req |-> ##1 ack)
        else begin
          rst = 1'b1;
          $display("REENTRANT_TICK_FAIL t=%0t", $time);
        end

      // Async `reject_on` action block also writes `rst = 1'b1` while another attempt is live!
      p_reentrant_async: assert property (@(posedge clk) disable iff (rst)
        reject_on (err) (req |-> ##3 ack))
        else begin
          rst = 1'b1;
          $display("REENTRANT_ASYNC_FAIL t=%0t", $time);
        end

      initial begin
        // Spawn 2 overlapping in-flight attempts on cycles 1 and 2, then fail on cycle 2!
        #2; req = 1'b1;
        @(posedge clk);  // t=5: attempt 1 spawned
        @(posedge clk);  // t=15: attempt 1 fails (writes rst=1 -> disables attempt 2!)
        #2; req = 1'b0; rst = 1'b0;
        @(posedge clk);  // t=25: clean cycle
        #2; req = 1'b1;
        @(posedge clk);  // t=35: attempt 3 spawned
        #1; req = 1'b0;
        #1; err = 1'b1;  // t=37: async reject_on fires and writes rst=1!
        #1; err = 1'b0; rst = 1'b0;
        @(posedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_reentrant_asan.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_GE(CountOutcomes(*res, "p_reentrant_tick", svpp::sim::AssertionOutcome::kFail), 1u);
  EXPECT_GE(CountOutcomes(*res, "p_reentrant_async", svpp::sim::AssertionOutcome::kFail), 1u);
  EXPECT_NE(res->stdout_text.find("REENTRANT_TICK_FAIL"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("REENTRANT_ASYNC_FAIL"), std::string::npos) << res->stdout_text;
}

// 11. IEEE 1800-2023 §10.4.2 Intra-Assignment Delayed NBA (Scalar & Indexed LHS)
TEST(SvppSchedSvaIeeeTest, DelayedNbaScalarAndIndexedLhsEvalAtScheduleTime) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      bit clk;
      bit q;
      int data[0:1];
      int idx, val;

      always @(posedge clk) q <= #3 1'b1;

      initial begin
        data[0] = 0;
        data[1] = 0;
        idx = 0;
        val = 7;
        data[idx] <= #2 val;
        idx = 1;
        val = 9;
        #1;
        clk = 1'b1;
        $display("ARR_EARLY %0d %0d", data[0], data[1]);
        #1;
        $display("SCALAR_EARLY %0d", q);
        #1;
        $display("ARR_LATE %0d %0d", data[0], data[1]);
        #2;
        $display("SCALAR_LATE %0d", q);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("delayed_nba.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  for (const auto backend :
       {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    svpp::sim::RunOptions opts;
    opts.backend = backend;
    opts.threads = 2;
    svpp::sim::Kernel kernel(*design, opts);
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("ARR_EARLY 0 0"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("SCALAR_EARLY 0"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("ARR_LATE 7 0"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("SCALAR_LATE 1"), std::string::npos) << res->stdout_text;
  }
}

// 12. IEEE 1800-2023 §9.4.2.3 Qualified Event Control (`@(posedge clk iff en)`)
TEST(SvppSchedSvaIeeeTest, QualifiedEdgeEventIffGuardFiltersTriggers) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      bit clk, en;
      int hits;
      always @(posedge clk iff en) hits = hits + 1;
      initial begin
        hits = 0;
        #1; clk = 1;
        #1; en = 1;
        #1; clk = 0;
        #1; clk = 1;
        #1; clk = 0;
        #1; en = 0;
        #1; clk = 1;
        #1;
        $display("IFF_HITS %0d", hits);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("guarded_edge.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  for (const auto backend :
       {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    svpp::sim::RunOptions opts;
    opts.backend = backend;
    opts.threads = 2;
    svpp::sim::Kernel kernel(*design, opts);
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("IFF_HITS 1"), std::string::npos) << res->stdout_text;
  }
}

// 13. IEEE 1800-2023 §16.9.3 `$sampled(expr)` Full-Width Preponed Value vs Live Post-NBA Value
TEST(SvppSchedSvaIeeeTest, SampledReturnsFullWidthPreponedValueInActionBlock) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      bit clk;
      logic [7:0] bus;
      int d, sampled_bus, sampled_d, live_d;
      always @(posedge clk) d <= 9;
      cover property (@(posedge clk) d == 3) begin
        sampled_bus = $sampled(bus);
        sampled_d = $sampled(d);
        live_d = d;
      end
      initial begin
        bus = 8'hA5;
        d = 3;
        sampled_bus = -1;
        sampled_d = -1;
        live_d = -1;
        #1; clk = 1;
        #1;
        $display("SAMPLED %0d %0d %0d", sampled_bus, sampled_d, live_d);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sampled_action.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("SAMPLED 165 3 9"), std::string::npos) << res->stdout_text;
}

// 14. IEEE 1800-2023 §16.9.3 `$past` Beyond 64 Cycles & Gated `$past(d, 1, en)` Across Long Gaps
TEST(SvppSchedSvaIeeeTest, PastHistoryBeyond64CyclesAndGatedSamplingAcrossLongGaps) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      bit clk, en;
      logic [7:0] d, proc_d65, proc_gated;
      int sva_d65_hits, sva_d68_hits, sva_gated_hits;

      always @(posedge clk) begin
        proc_d65 <= $past(d, 65);
        proc_gated <= $past(d, 1, en);
      end

      cover property (@(posedge clk) (d == 8'd70) && ($past(d, 65) == 8'd5))
        sva_d65_hits = sva_d65_hits + 1;
      cover property (@(posedge clk) (d == 8'd70) && ($past(d, 68) == 8'd2))
        sva_d68_hits = sva_d68_hits + 1;
      cover property (@(posedge clk) (d == 8'd70) && ($past(d, 1, en) == 8'd3))
        sva_gated_hits = sva_gated_hits + 1;

      initial begin
        sva_d65_hits = 0;
        sva_d68_hits = 0;
        sva_gated_hits = 0;
        for (int i = 1; i <= 70; i++) begin
          d = i[7:0];
          en = (i == 3);
          #1 clk = 1;
          #1 clk = 0;
        end
        #1;
        $display("PAST %0d %0d %0d %0d %0d",
                 proc_d65, proc_gated, sva_d65_hits, sva_d68_hits, sva_gated_hits);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("past_deep_gated.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("PAST 5 3 1 1 1"), std::string::npos) << res->stdout_text;
}

// 15. Multi-clock SVA async `reject_on` tracks `assertions_failed_unhandled` and `has_fail_action`
TEST(SvppSchedSvaIeeeTest, MultiClkAsyncRejectOnTracksUnhandledCounter) {
  // Without an `else` action block: unhandled failure count must increment.
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        logic clk1 = 1'b0;
        logic clk2 = 1'b0;
        logic a = 1'b0;
        logic b = 1'b0;
        logic err = 1'b0;

        p_mc_rej_unhandled: assert property (
          @(posedge clk1) reject_on (err) (a |=> @(posedge clk2) b));

        initial begin
          a = 1'b1;
          b = 1'b0;
          #5 clk1 = 1'b1;
          #2 a = 1'b0;
          #1 err = 1'b1;
          #1 err = 1'b0;
          #6 clk2 = 1'b1;
          #5 $finish;
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("mc_rej_unhandled.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    svpp::sim::Kernel kernel(*design);
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 1u);
    EXPECT_EQ(res->assertions_failed_unhandled, 1u);
    size_t fail_events = 0;
    for (const auto& ev : res->assertion_events) {
      if (ev.outcome == svpp::sim::AssertionOutcome::kFail) {
        ++fail_events;
        EXPECT_FALSE(ev.has_fail_action) << ev.label;
        EXPECT_EQ(ev.time, 8u);
      }
    }
    EXPECT_EQ(fail_events, 1u);
  }

  // With an `else` action block: handled failure must NOT increment unhandled count.
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        logic clk1 = 1'b0;
        logic clk2 = 1'b0;
        logic a = 1'b0;
        logic b = 1'b0;
        logic err = 1'b0;
        int handled = 0;

        p_mc_rej_handled: assert property (
          @(posedge clk1) reject_on (err) (a |=> @(posedge clk2) b))
          else handled = handled + 1;

        initial begin
          a = 1'b1;
          b = 1'b0;
          #5 clk1 = 1'b1;
          #2 a = 1'b0;
          #1 err = 1'b1;
          #1 err = 1'b0;
          #6 clk2 = 1'b1;
          #5 $display("HANDLED=%0d", handled);
          $finish;
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("mc_rej_handled.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    svpp::sim::Kernel kernel(*design);
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 1u);
    EXPECT_EQ(res->assertions_failed_unhandled, 0u);
    EXPECT_NE(res->stdout_text.find("HANDLED=1"), std::string::npos) << res->stdout_text;
    size_t fail_events = 0;
    for (const auto& ev : res->assertion_events) {
      if (ev.outcome == svpp::sim::AssertionOutcome::kFail) {
        ++fail_events;
        EXPECT_TRUE(ev.has_fail_action) << ev.label;
        EXPECT_EQ(ev.time, 8u);
      }
    }
    EXPECT_EQ(fail_events, 1u);
  }
}

}  // namespace
