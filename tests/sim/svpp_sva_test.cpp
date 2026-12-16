/// @file svpp_sva_test.cpp
/// @brief Comprehensive IEEE 1800-2023 §16 SVA Runtime Monitor test suite:
///   - Immediate `assert` / `assume` / `cover` with pass/fail action blocks & labels
///   - Concurrent `assert property` / `assume property` / `cover property`
///   - Named `property ... endproperty` & `sequence ... endsequence` (with formal args)
///   - `disable iff`, overlapping `|->`, non-overlapping `|=>`, `##N`, `##[m:n]`
///   - Sampled-value functions `$past`, `$rose`, `$fell`, `$stable`
///   - Structured `AssertionEvent` emission into `RunResult` and `WaveDb`

#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

TEST(SvppSvaTest, SeverityInAssertionActionsStopsAtFatal) {
  using svpp::sim::BackendKind;
  // A successful condition must not hide severity tasks in its action block.
  for (const std::string_view source : {
           R"sv(module tb;
             initial begin
               assert #0 (1) begin
                 $error;
                 $display("continued");
                 $fatal;
                 $display("unreachable");
               end
               assert #0 (1) $display("unreachable queued action");
               #1 $finish;
             end
           endmodule)sv",
           R"sv(module tb;
             bit clk;
             initial begin #1 clk = 1; #2 $finish; end
             assert property (@(posedge clk) 1) begin
               $error("problem");
               $display("continued");
               $fatal(1, "stop");
               $display("unreachable");
             end
           endmodule)sv",
       }) {
    SCOPED_TRACE(source);
    auto design = svpp::frontend::CompileString("action.sv", std::string(source));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    for (const auto backend : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
      SCOPED_TRACE(static_cast<int>(backend));
      svpp::sim::Kernel kernel(*design, svpp::sim::RunOptions{.backend = backend, .threads = 4});
      const auto result = kernel.Run();
      ASSERT_TRUE(result.has_value()) << result.error().Format();
      EXPECT_EQ(result->assertions_failed, 0u);
      EXPECT_EQ(result->error_count, 1u);
      EXPECT_EQ(result->fatal_count, 1u);
      EXPECT_NE(result->stdout_text.find("continued"), std::string::npos);
      EXPECT_EQ(result->stdout_text.find("unreachable"), std::string::npos);
    }
  }
}

TEST(SvppSvaTest, ImmediateAndDeferredActionsIdentifyRepeatedInstances) {
  const auto design = svpp::frontend::CompileString("instances.sv", R"sv(
    module child(input logic ok);
      initial begin
        #1;
        check_now: assert (ok);
        assert #0 (ok);
      end
    endmodule
    module top;
      child good(1'b1);
      child bad(1'b0);
    endmodule
  )sv");
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto result = kernel.Run();
  ASSERT_TRUE(result.has_value()) << result.error().Format();
  ASSERT_EQ(result->assertion_events.size(), 4u);
  EXPECT_EQ(result->assertions_passed, 2u);
  EXPECT_EQ(result->assertions_failed, 2u);
  for (const auto& ev : result->assertion_events) {
    const bool pass = ev.outcome == svpp::sim::AssertionOutcome::kPass;
    EXPECT_TRUE(ev.label.starts_with(pass ? "top.good." : "top.bad.")) << ev.label;
  }
}

TEST(SvppSvaTest, ImmediateAssertAssumeCoverAndActionBlocks) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] a;
      int pass_cnt, fail_cnt, cov_cnt;
      initial begin
        pass_cnt = 0; fail_cnt = 0; cov_cnt = 0;
        a = 8'd10;
        chk_ok: assert (a == 8'd10) pass_cnt = pass_cnt + 1; else fail_cnt = fail_cnt + 1;
        chk_bad: assert (a == 8'd99) pass_cnt = pass_cnt + 1; else fail_cnt = fail_cnt + 1;
        cov_hit: cover (a > 8'd5) cov_cnt = cov_cnt + 1;
        assume (a != 8'd0);
        $display("IMM p=%0d f=%0d c=%0d", pass_cnt, fail_cnt, cov_cnt);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("imm_sva.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::wavedb::WaveDb db;
  svpp::wavedb::WaveDbRecorder rec(db, *design);
  svpp::sim::Kernel kernel(*design);
  kernel.SetPhaseHook(&rec);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_NE(res->stdout_text.find("IMM p=1 f=1 c=1"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->assertions_passed, 2u);
  EXPECT_EQ(res->assertions_failed, 1u);
  EXPECT_EQ(res->assertions_covered, 1u);
  ASSERT_EQ(db.Assertions().size(), 4u);
  EXPECT_EQ(db.Assertions()[1].label, "chk_bad");
  EXPECT_EQ(db.Assertions()[1].outcome, "fail");
}

TEST(SvppSvaTest, ConcurrentImplicationRangeDelaysDisableIffAndSampledFuncs) {
  constexpr std::string_view kSv = R"sv(
    module sva_dut;
      logic clk = 1'b0;
      logic rst_n = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      logic [7:0] cnt = 8'd0;

      always #5 clk = ~clk;

      sequence s_ack_win(sig);
        ##[1:2] sig;
      endsequence

      property p_req_ack;
        @(posedge clk) disable iff (!rst_n)
          req |-> s_ack_win(ack);
      endproperty

      // 1. Named property + named sequence with `|-> ##[1:2]` + `disable iff`
      p_handshake: assert property (p_req_ack)
        else $display("HANDSHAKE_FAIL t=%0t", $time);

      // 2. Non-overlapping `|=>` + `$past` monotonicity check
      p_inc: assert property (@(posedge clk) disable iff (!rst_n)
        $rose(req) |=> (cnt == $past(cnt) + 8'd1));

      // 3. `$fell` cover property
      c_req_fell: cover property (@(posedge clk) disable iff (!rst_n) $fell(req));

      // 4. `$stable` check when req is low
      p_stable_low: assert property (@(posedge clk) disable iff (!rst_n)
        (!req && $past(!req)) |-> $stable(cnt));

      initial begin
        // During reset: req=1 with no ack must be disabled by `disable iff (!rst_n)`!
        rst_n = 1'b0; req = 1'b1; ack = 1'b0;
        #12;
        rst_n = 1'b1; req = 1'b0; ack = 1'b0;
        @(negedge clk);
        // Cycle A: req rises, cnt increments next cycle, ack arrives 2 cycles later (PASS!)
        req = 1'b1;
        @(negedge clk);
        req = 1'b0; cnt = 8'd1;
        @(negedge clk);
        ack = 1'b1;
        @(negedge clk);
        ack = 1'b0;
        // Cycle B: req pulses again, cnt increments, ack NEVER arrives -> p_handshake MUST FAIL!
        @(negedge clk);
        req = 1'b1;
        @(negedge clk);
        req = 1'b0; cnt = 8'd2;
        @(negedge clk);
        @(negedge clk);
        @(negedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("conc_sva.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  EXPECT_EQ(design->assertions.size(), 4u);

  svpp::wavedb::WaveDb db;
  svpp::wavedb::WaveDbRecorder rec(db, *design);
  svpp::sim::Kernel kernel(*design);
  kernel.SetPhaseHook(&rec);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  // `p_handshake` passed once (Cycle A) and failed once (Cycle B) with fail action block!
  uint32_t hs_pass = 0;
  uint32_t hs_fail = 0;
  uint32_t inc_pass = 0;
  uint32_t inc_fail = 0;
  uint32_t fell_cov = 0;
  for (const auto& ev : db.Assertions()) {
    if (ev.label == "sva_dut.p_handshake") {
      if (ev.outcome == "pass")
        ++hs_pass;
      if (ev.outcome == "fail")
        ++hs_fail;
    } else if (ev.label == "sva_dut.p_inc") {
      if (ev.outcome == "pass")
        ++inc_pass;
      if (ev.outcome == "fail")
        ++inc_fail;
    } else if (ev.label == "sva_dut.c_req_fell" && ev.outcome == "cover") {
      ++fell_cov;
    }
  }
  EXPECT_EQ(hs_pass, 1u);
  EXPECT_EQ(hs_fail, 1u);
  EXPECT_GE(inc_pass, 2u);
  EXPECT_EQ(inc_fail, 0u);
  EXPECT_GE(fell_cov, 2u);
  EXPECT_NE(res->stdout_text.find("HANDSHAKE_FAIL"), std::string::npos) << res->stdout_text;
}

}  // namespace
