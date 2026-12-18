/// @file svpp_sva_abort_expect_checker_test.cpp
/// @brief IEEE 1800-2023 §16.12.11 Abort & `disable iff`, §16.17 Procedural `expect`,
///        and §17.3/§17.7/§11.12 Procedural `checker`, `rand` Free Variables & Untyped `let`:
///        - `disable iff` & `default disable iff` preemption
///        - `accept_on`, `reject_on`, `sync_accept_on`, `sync_reject_on`
///        - Procedural blocking `expect(property)` in `initial`, `task`, `fork`, `program`
///        - Procedural-loop `checker`, `rand`/`rand const` free vars, untyped `let`

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::sim::AssertionOutcome;
using svpp::sim::AssertionStats;
using svpp::sim::BackendKind;
using svpp::sim::RunResult;

svpp::Result<RunResult> CompileAndRun(std::string_view sv,
                                      BackendKind backend = BackendKind::kCpuScalar) {
  auto design = svpp::frontend::CompileString("sva_abort_expect_chk.sv", std::string(sv));
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design, svpp::sim::RunOptions{.backend = backend, .threads = 2});
  return kernel.Run();
}

uint32_t CountOutcomes(const RunResult& res, std::string_view label_substr,
                       AssertionOutcome outcome) {
  uint32_t count = 0;
  for (const auto& ev : res.assertion_events) {
    if (ev.label.find(label_substr) != std::string::npos && ev.outcome == outcome) {
      ++count;
    }
  }
  return count;
}

std::optional<AssertionStats> FindStats(const RunResult& res, std::string_view label_substr) {
  for (const auto& st : res.assertion_stats) {
    if (st.label.find(label_substr) != std::string::npos) {
      return st;
    }
  }
  return std::nullopt;
}

// =============================================================================
// 5. `disable iff` & `default disable iff` Preemption — 4 Scenarios
// =============================================================================

TEST(SvppSvaAbortExpectCheckerTest, DisableIffPreemptResetPowerCycle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b1;
      logic req = 1'b0;
      logic ack = 1'b0;
      int pass_act = 0;
      int fail_act = 0;
      always #5 clk = ~clk;

      default disable iff (rst);

      p_def_dis: assert property (@(posedge clk) req |-> ##2 ack)
        pass_act = pass_act + 1;
        else fail_act = fail_act + 1;

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        $assertvacuousoff;
        // Under initial reset: req=1 must NOT start/fail!
        rst = 1'b1; req = 1'b1; ack = 1'b0;
        tick(); tick();
        // Deassert reset, start attempt, then power-cycle reset mid-flight -> preempted cleanly!
        rst = 1'b0; req = 1'b1; tick();
        req = 1'b0;
        #1; rst = 1'b1;  // async reset preempts in-flight attempt!
        tick();
        rst = 1'b0;
        // Post-reset clean pass!
        req = 1'b1; tick();
        req = 1'b0; tick();
        ack = 1'b1; tick();
        ack = 1'b0; tick();
        $display("DIS p=%0d f=%0d", pass_act, fail_act);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("DIS p=1 f=0"), std::string::npos) << res->stdout_text;
  const auto st = FindStats(*res, "p_def_dis");
  ASSERT_TRUE(st.has_value());
  EXPECT_EQ(st->nonvacuous_pass_count, 1u);
  EXPECT_EQ(st->fail_count, 0u);
  EXPECT_GE(st->disabled_count, 1u);
}

TEST(SvppSvaAbortExpectCheckerTest, DisableIffPreemptOverlappingAttempts) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      always #5 clk = ~clk;

      p_ovl_dis: assert property (@(posedge clk) disable iff (rst) req |-> ##3 ack);

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // Spawn 3 overlapping attempts on cycles 1, 2, 3!
        req = 1'b1; tick();
        req = 1'b1; tick();
        req = 1'b1; tick();
        req = 1'b0;
        // Preempt all 3 in-flight attempts before any of them can fail!
        #1; rst = 1'b1;
        #1; rst = 1'b0;
        tick(); tick(); tick();
        // Now spawn 1 attempt that genuinely fails!
        req = 1'b1; tick();
        req = 1'b0; tick(); tick(); tick(); tick();
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "p_ovl_dis", AssertionOutcome::kDisabled), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_ovl_dis", AssertionOutcome::kFail), 1u);
}

TEST(SvppSvaAbortExpectCheckerTest, DisableIffPreemptZeroDelayGlitch) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      always #5 clk = ~clk;

      p_glitch_dis: assert property (@(posedge clk) disable iff (rst) req |-> ##2 ack);

      initial begin
        #2; req = 1'b1;
        @(posedge clk);  // t=5: attempt starts
        #1; req = 1'b0;
        // Zero-delay async glitch strictly between t=5 and t=15 at t=8!
        #2; rst = 1'b1; #0; rst = 1'b0;
        @(posedge clk);  // t=15
        @(posedge clk);  // t=25: would fail if not preempted at t=8!
        #2;
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "p_glitch_dis", AssertionOutcome::kFail), 0u);
  bool disabled_at_t8 = false;
  for (const auto& ev : res->assertion_events) {
    if (ev.label.find("p_glitch_dis") != std::string::npos &&
        ev.outcome == AssertionOutcome::kDisabled && ev.time == 8u) {
      disabled_at_t8 = true;
    }
  }
  EXPECT_TRUE(disabled_at_t8);
}

TEST(SvppSvaAbortExpectCheckerTest, DisableIffPreemptScopedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module domain_blk(input logic clk, input logic rst, input logic req, input logic ack);
      default disable iff (rst);
      p_dom: assert property (@(posedge clk) req |-> ##2 ack);
    endmodule

    module top;
      logic clk = 1'b0;
      logic rst_a = 1'b0, rst_b = 1'b0;
      logic req = 1'b0, ack = 1'b0;
      always #5 clk = ~clk;

      domain_blk u_dom_a(.clk(clk), .rst(rst_a), .req(req), .ack(ack));
      domain_blk u_dom_b(.clk(clk), .rst(rst_b), .req(req), .ack(ack));

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        req = 1'b1; tick();
        req = 1'b0;
        // Reset ONLY domain A mid-flight; domain B remains active and must fail!
        #1; rst_a = 1'b1; #1; rst_a = 1'b0;
        tick(); tick(); tick();
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "u_dom_a.p_dom", AssertionOutcome::kDisabled), 1u);
  EXPECT_EQ(CountOutcomes(*res, "u_dom_a.p_dom", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "u_dom_b.p_dom", AssertionOutcome::kDisabled), 0u);
  EXPECT_EQ(CountOutcomes(*res, "u_dom_b.p_dom", AssertionOutcome::kFail), 1u);
}

// =============================================================================
// 6. `accept_on` / `reject_on` / `sync_accept_on` / `sync_reject_on` — 4 Scenarios
// =============================================================================

TEST(SvppSvaAbortExpectCheckerTest, SyncAcceptRejectOnResetPowerCycle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0, ack = 1'b0;
      logic a_acc = 1'b0, a_rej = 1'b0;
      logic s_acc = 1'b0, s_rej = 1'b0;
      int p_aa = 0, f_ar = 0, p_sa = 0, f_sr = 0;
      always #5 clk = ~clk;

      p_aacc: assert property (@(posedge clk) accept_on (a_acc) (req |-> ##3 ack))
        p_aa = p_aa + 1;
      p_arej: assert property (@(posedge clk) reject_on (a_rej) (req |-> ##3 ack))
        else f_ar = f_ar + 1;
      p_sacc: assert property (@(posedge clk) req |-> sync_accept_on (s_acc) (##3 ack))
        p_sa = p_sa + 1;
      p_srej: assert property (@(posedge clk) req |-> sync_reject_on (s_rej) (##3 ack))
        else f_sr = f_sr + 1;

      initial begin
        $assertvacuousoff;
        #2; req = 1'b1;
        @(posedge clk);  // t=5: start attempts
        #1; req = 1'b0;
        #1; a_acc = 1'b1; a_rej = 1'b1;  // t=7: async abort!
        #1; a_acc = 1'b0; a_rej = 1'b0;
        @(posedge clk);  // t=15
        #2; s_acc = 1'b1; s_rej = 1'b1;
        @(posedge clk);  // t=25: sync abort!
        #2; s_acc = 1'b0; s_rej = 1'b0;
        @(posedge clk);
        $display("ABT aa=%0d ar=%0d sa=%0d sr=%0d", p_aa, f_ar, p_sa, f_sr);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("ABT aa=1 ar=1 sa=1 sr=1"), std::string::npos)
      << res->stdout_text;
  EXPECT_EQ(CountOutcomes(*res, "p_aacc", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_arej", AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_sacc", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_srej", AssertionOutcome::kFail), 1u);
}

TEST(SvppSvaAbortExpectCheckerTest, SyncAcceptRejectOnOverlappingAttempts) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0, ack = 1'b0;
      logic s_acc = 1'b0, s_rej = 1'b0;
      always #5 clk = ~clk;

      p_ovl_sacc: assert property (@(posedge clk) sync_accept_on (s_acc) (req |-> ##3 ack));
      p_ovl_srej: assert property (@(posedge clk) sync_reject_on (s_rej) (req |-> ##3 ack));

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // Spawn 2 overlapping in-flight attempts on cycles 1 and 2.
        req = 1'b1; tick();
        req = 1'b1; tick();
        // On cycle 3: assert s_acc & s_rej synchronously -> BOTH overlapping attempts resolve!
        req = 1'b0; s_acc = 1'b1; s_rej = 1'b1; tick();
        s_acc = 1'b0; s_rej = 1'b0; tick(); tick();
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // Cycle 1 & 2 spawned 2 overlapping attempts + cycle 3 fresh attempt also sees s_acc/s_rej = 1!
  EXPECT_EQ(CountOutcomes(*res, "p_ovl_sacc", AssertionOutcome::kPass), 3u);
  EXPECT_EQ(CountOutcomes(*res, "p_ovl_sacc", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "p_ovl_srej", AssertionOutcome::kFail), 3u);
}

TEST(SvppSvaAbortExpectCheckerTest, SyncAcceptRejectOnZeroDelayGlitch) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0, ack = 1'b0;
      logic a_acc = 1'b0, a_rej = 1'b0;
      logic s_acc = 1'b0, s_rej = 1'b0;
      always #5 clk = ~clk;

      p_ga: assert property (@(posedge clk) accept_on (a_acc) (req |-> ##2 ack));
      p_gr: assert property (@(posedge clk) reject_on (a_rej) (req |-> ##2 ack));
      p_sa: assert property (@(posedge clk) sync_accept_on (s_acc) (req |-> ##2 ack));
      p_sr: assert property (@(posedge clk) sync_reject_on (s_rej) (req |-> ##2 ack));

      initial begin
        #2; req = 1'b1;
        @(posedge clk);  // t=5: attempts start
        #1; req = 1'b0;
        // Zero-delay glitch strictly between t=5 and t=15 at t=7!
        #1;
        a_acc = 1'b1; a_rej = 1'b1; s_acc = 1'b1; s_rej = 1'b1;
        #0;
        a_acc = 1'b0; a_rej = 1'b0; s_acc = 1'b0; s_rej = 1'b0;
        @(posedge clk);  // t=15: s_acc/s_rej saw 0 in Preponed!
        #2; ack = 1'b1;
        @(posedge clk);  // t=25: p_sa and p_sr BOTH pass normally via ack=1!
        #2; ack = 1'b0;
        @(posedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "p_ga", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_gr", AssertionOutcome::kFail), 1u);
  // Sync operators ignored the mid-cycle zero-delay glitch and completed cleanly via ack=1!
  EXPECT_EQ(CountOutcomes(*res, "p_sa", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_sa", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "p_sr", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_sr", AssertionOutcome::kFail), 0u);
}

TEST(SvppSvaAbortExpectCheckerTest, SyncAcceptRejectOnScopedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module child_abt(input logic clk, input logic req, input logic ack, input logic err,
                     output int fail_act);
      initial fail_act = 0;
      p_rej: assert property (@(posedge clk) sync_reject_on (err) (req |-> ##2 ack))
        else fail_act = fail_act + 1;
    endmodule

    module top;
      logic clk = 1'b0;
      logic req = 1'b0, ack = 1'b0, err = 1'b0;
      int fa0, fa1;
      always #5 clk = ~clk;

      child_abt u_0(.clk(clk), .req(req), .ack(ack), .err(err), .fail_act(fa0));
      child_abt u_1(.clk(clk), .req(req), .ack(ack), .err(err), .fail_act(fa1));

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        $assertfailoff(1, top.u_0);
        req = 1'b1; tick();
        req = 1'b0; err = 1'b1; tick();
        err = 1'b0; tick();
        $display("SABT fa0=%0d fa1=%0d", fa0, fa1);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("SABT fa0=0 fa1=2"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(CountOutcomes(*res, "u_0.p_rej", AssertionOutcome::kFail), 2u);
  EXPECT_EQ(CountOutcomes(*res, "u_1.p_rej", AssertionOutcome::kFail), 2u);
}

// =============================================================================
// 7. Procedural Blocking `expect(property)` Statement — 4 Scenarios
// =============================================================================

TEST(SvppSvaAbortExpectCheckerTest, ExpectBlockingProcResetPowerCycle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      int log_pass = 0;
      int log_fail = 0;
      always #5 clk = ~clk;

      // Stimulus generator
      initial begin
        // Txn 1: req at t=5, ack at t=15 -> expect #1 PASSES at t=15!
        #2; req = 1'b1;
        @(posedge clk);  // t=5
        #2; req = 1'b0; ack = 1'b1;
        @(posedge clk);  // t=15
        #2; ack = 1'b0;
        // Txn 2: req at t=25, ack stays 0 -> expect #2 FAILS at t=35!
        req = 1'b1;
        @(posedge clk);  // t=25
        #2; req = 1'b0;
        @(posedge clk);  // t=35
        // Txn 3: req at t=45, then reset preempts expect #3 at t=48!
        #2; req = 1'b1;
        @(posedge clk);  // t=45
        #3; rst = 1'b1;  // t=48: async disable iff unblocks expect #3 with no action!
        #2; rst = 1'b0; req = 1'b0;
      end

      // Blocking procedural consumer using `expect`!
      initial begin
        exp_pass: expect (@(posedge clk) disable iff (rst) req ##1 ack)
          begin
            log_pass = log_pass + 1;
            $display("EXP1_PASS t=%0t", $time);
          end
        else
          log_fail = log_fail + 1;

        $display("AFTER_EXP1 t=%0t", $time);

        exp_fail: expect (@(posedge clk) disable iff (rst) req ##1 ack)
          log_pass = log_pass + 1;
        else
          begin
            log_fail = log_fail + 1;
            $display("EXP2_FAIL t=%0t", $time);
          end

        $display("AFTER_EXP2 t=%0t", $time);

        exp_dis: expect (@(posedge clk) disable iff (rst) req ##2 ack)
          log_pass = log_pass + 1;
        else
          log_fail = log_fail + 1;

        $display("AFTER_EXP3 t=%0t p=%0d f=%0d", $time, log_pass, log_fail);
        $finish;
      end
    endmodule
  )sv";

  for (auto backend : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    auto res = CompileAndRun(kSv, backend);
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    const std::string& out = res->stdout_text;
    EXPECT_NE(out.find("EXP1_PASS t=15"), std::string::npos) << out;
    EXPECT_NE(out.find("AFTER_EXP1 t=15"), std::string::npos) << out;
    EXPECT_NE(out.find("EXP2_FAIL t=35"), std::string::npos) << out;
    EXPECT_NE(out.find("AFTER_EXP2 t=35"), std::string::npos) << out;
    EXPECT_NE(out.find("AFTER_EXP3 t=48 p=1 f=1"), std::string::npos) << out;
    EXPECT_EQ(CountOutcomes(*res, "exp_pass", AssertionOutcome::kPass), 1u);
    EXPECT_EQ(CountOutcomes(*res, "exp_fail", AssertionOutcome::kFail), 1u);
    EXPECT_EQ(CountOutcomes(*res, "exp_dis", AssertionOutcome::kDisabled), 1u);
  }
}

TEST(SvppSvaAbortExpectCheckerTest, ExpectBlockingProcOverlappingAttempts) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic [7:0] bus = 8'd0;
      int hits = 0;
      always #5 clk = ~clk;

      task automatic wait_for_val(input logic [7:0] target);
        exp_task: expect (@(posedge clk) ##[0:4] (bus == target))
          begin
            hits = hits + 1;
            $display("HIT_%0d t=%0t", target, $time);
          end
        else
          $display("MISS_%0d t=%0t", target, $time);
      endtask

      initial begin
        #2; bus = 8'd10;
        @(posedge clk);  // t=5
        #2; bus = 8'd20;
        @(posedge clk);  // t=15
        #2; bus = 8'd30;
        @(posedge clk);  // t=25
        #2; bus = 8'd40;
        @(posedge clk);  // t=35
      end

      initial begin
        // Two overlapping forked `expect` calls with distinct automatic `target` values!
        fork
          wait_for_val(8'd20);
          wait_for_val(8'd30);
        join
        $display("JOINED t=%0t hits=%0d", $time, hits);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const std::string& out = res->stdout_text;
  EXPECT_NE(out.find("HIT_20 t=15"), std::string::npos) << out;
  EXPECT_NE(out.find("HIT_30 t=25"), std::string::npos) << out;
  EXPECT_NE(out.find("JOINED t=25 hits=2"), std::string::npos) << out;
  EXPECT_EQ(CountOutcomes(*res, "exp_task", AssertionOutcome::kPass), 2u);
}

TEST(SvppSvaAbortExpectCheckerTest, ExpectBlockingProcZeroDelayGlitch) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic sig = 1'b0;
      logic abort_ok = 1'b0;
      int p_cnt = 0;
      always #5 clk = ~clk;

      initial begin
        // At t=5: sig=1 in Preponed, then zero-delay glitch before t=15.
        #2; sig = 1'b1;
        @(posedge clk);  // t=5
        #2; sig = 1'b0;
        // Glitch sig 0->1->0 at t=8 (must be ignored by Preponed sample at t=15!)
        #1; sig = 1'b1; #0; sig = 1'b0;
        @(posedge clk);  // t=15: sig is 0!
        #2; abort_ok = 1'b1;  // t=17: async accept_on completes expect #2!
        #1; abort_ok = 1'b0;
        @(posedge clk);  // t=25
      end

      initial begin
        // Wait for t=5 posedge first: IEEE §16.17 says expect starts on NEXT edge (t=15)!
        @(posedge clk);  // t=5 Active
        exp_next: expect (@(posedge clk) !sig)
          begin
            p_cnt = p_cnt + 1;
            $display("NEXT_OK t=%0t", $time);
          end
        else
          $display("NEXT_BAD t=%0t", $time);

        exp_acc: expect (@(posedge clk) accept_on (abort_ok) (##3 sig))
          begin
            p_cnt = p_cnt + 1;
            $display("ACC_OK t=%0t", $time);
          end;
        $display("EXP_G p=%0d", p_cnt);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const std::string& out = res->stdout_text;
  EXPECT_NE(out.find("NEXT_OK t=15"), std::string::npos) << out;
  EXPECT_NE(out.find("ACC_OK t=17"), std::string::npos) << out;
  EXPECT_NE(out.find("EXP_G p=2"), std::string::npos) << out;
}

TEST(SvppSvaAbortExpectCheckerTest, ExpectBlockingProcScopedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module exp_worker(input logic clk, input logic go, input logic done, output int res_cnt);
      initial begin
        res_cnt = 0;
        @(posedge go);
        exp_w: expect (@(posedge clk) ##2 done)
          res_cnt = res_cnt + 1;
        else
          res_cnt = res_cnt + 10;
      end
    endmodule

    module top;
      logic clk = 1'b0;
      logic go = 1'b0;
      logic done = 1'b0;
      int r0, r1;
      always #5 clk = ~clk;

      exp_worker u_w0(.clk(clk), .go(go), .done(done), .res_cnt(r0));
      exp_worker u_w1(.clk(clk), .go(go), .done(done), .res_cnt(r1));

      initial begin
        #2; go = 1'b1;
        @(posedge clk);  // t=5: both u_w0 & u_w1 start expect
        #2;
        // Kill ONLY expect (assertion_type=16) inside u_w0! u_w1 continues and passes at t=25!
        $assertcontrol(5, 16, 7, 0, top.u_w0);
        @(posedge clk);  // t=15
        #2; done = 1'b1;
        @(posedge clk);  // t=25: u_w1 passes!
        #2;
        $display("EXP_H r0=%0d r1=%0d", r0, r1);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("EXP_H r0=0 r1=1"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(CountOutcomes(*res, "u_w0.exp_w", AssertionOutcome::kDisabled), 1u);
  EXPECT_EQ(CountOutcomes(*res, "u_w1.exp_w", AssertionOutcome::kPass), 1u);
}

// =============================================================================
// 8. Procedural-Loop `checker`, `rand` Free Variables & Untyped `let` — 4 Scenarios
// =============================================================================

TEST(SvppSvaAbortExpectCheckerTest, CheckerProcRandLetResetPowerCycle) {
  constexpr std::string_view kSv = R"sv(
    checker rand_let_chk(clk, rst_n, valid, untyped payload);
      rand logic [3:0] free_tok;
      rand const logic [3:0] const_id;
      let base_min = 8'd1;
      let in_bounds(v, lo = base_min, hi = 8'd100) = ((v >= lo) && (v <= hi));
      let valid_pkt(v) = (in_bounds(v) && !$isunknown(free_tok) && !$isunknown(const_id));

      a_pkt: assert property (@(posedge clk) disable iff (!rst_n)
        valid |-> valid_pkt(payload));
      c_tok: cover property (@(posedge clk) disable iff (!rst_n)
        (free_tok == free_tok) && (const_id == const_id));
    endchecker

    module top;
      logic clk = 1'b0;
      logic rst_n = 1'b0;
      logic valid = 1'b0;
      logic [7:0] payload = 8'd0;
      always #5 clk = ~clk;

      always @(posedge clk) begin
        rand_let_chk u_chk(clk, rst_n, valid, payload);
      end

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        rst_n = 1'b0; valid = 1'b1; payload = 8'd0; tick();  // disabled by reset
        rst_n = 1'b1; valid = 1'b1; payload = 8'd50; tick();  // PASS (1 <= 50 <= 100)
        valid = 1'b1; payload = 8'd150; tick();               // FAIL (> 100)
        valid = 1'b0; tick();
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "u_chk.a_pkt", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "u_chk.a_pkt", AssertionOutcome::kFail), 1u);
  EXPECT_GE(CountOutcomes(*res, "u_chk.c_tok", AssertionOutcome::kCover), 3u);
}

TEST(SvppSvaAbortExpectCheckerTest, CheckerProcRandLetOverlappingAttempts) {
  constexpr std::string_view kSv = R"sv(
    checker lane_pipe_chk(clk, req, ack, untyped tag);
      rand logic [1:0] fv_lane;
      let tag_ok(t) = ((t != 8'h00) && (fv_lane == fv_lane));
      a_hs: assert property (@(posedge clk) req |-> ##1 (ack && tag_ok(tag)));
    endchecker

    module top;
      logic clk = 1'b0;
      logic [2:0] req = 3'b000;
      logic [2:0] ack = 3'b000;
      logic [7:0] tags [0:2];
      always #5 clk = ~clk;

      // Procedural `for` loop instantiating 3 independent concurrent checker lanes!
      always @(posedge clk) begin
        for (int i = 0; i < 3; i = i + 1) begin
          lane_pipe_chk u_lane(clk, req[i], ack[i], tags[i]);
        end
      end

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        tags[0] = 8'h11; tags[1] = 8'h22; tags[2] = 8'h00;
        // Start overlapping requests on lanes 0, 1, 2!
        req = 3'b111; tick();
        // Lane 0 & 1 ack with valid non-zero tag -> PASS; lane 2 has tag 0 -> FAIL!
        req = 3'b000; ack = 3'b111; tick();
        ack = 3'b000; tick();
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "u_lane_0.a_hs", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "u_lane_0.a_hs", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "u_lane_1.a_hs", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "u_lane_1.a_hs", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "u_lane_2.a_hs", AssertionOutcome::kFail), 1u);
}

TEST(SvppSvaAbortExpectCheckerTest, CheckerProcRandLetZeroDelayGlitch) {
  constexpr std::string_view kSv = R"sv(
    checker dual_chk(clk, untyped a, untyped b);
      let eq64(x, y) = (x === y);
      // Deferred #0 assertion inlined procedurally (glitch-flushed!) + concurrent check!
      d0_eq: assert #0 (eq64(a, b));
      p_eq:  assert property (@(posedge clk) eq64(a, b));
    endchecker

    module top;
      logic clk = 1'b0;
      logic en = 1'b0;
      logic [63:0] wide_a = 64'h0;
      logic [63:0] wide_b = 64'h0;
      assign wide_b = wide_a;
      always #5 clk = ~clk;

      always_comb begin
        if (en) begin
          dual_chk u_dual(clk, wide_a, wide_b);
        end
      end

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        en = 1'b1;
        wide_a = 64'hDEAD_BEEF_CAFE_BABE;  // 64-bit untyped let + delta glitch flushed!
        tick();
        wide_a = 64'h0123_4567_89AB_CDEF;
        tick();
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "d0_eq", AssertionOutcome::kFail), 0u);
  EXPECT_GE(CountOutcomes(*res, "d0_eq", AssertionOutcome::kPass), 2u);
  EXPECT_EQ(CountOutcomes(*res, "u_dual.p_eq", AssertionOutcome::kFail), 0u);
  EXPECT_GE(CountOutcomes(*res, "u_dual.p_eq", AssertionOutcome::kPass), 2u);
}

TEST(SvppSvaAbortExpectCheckerTest, CheckerProcRandLetScopedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    package math_let_pkg;
      let add_bias(x, bias = 8'd10) = (x + bias);
      let scaled_add(x, y = 8'd2) = (add_bias(x) * y);
    endpackage

    checker scoped_chk(clk, en, untyped val);
      rand logic [3:0] fv;
      a_chk: assert property (@(posedge clk) en |-> ((val >= 8'd20) && (fv == fv)));
    endchecker

    module sub_unit(input logic clk, input logic en, input logic [7:0] raw_in);
      import math_let_pkg::*;
      logic [7:0] local_off = 8'd5;
      // Local scope capture (`local_off`) + nested package `let` with default & named args!
      let computed(v) = (scaled_add(.x(v)) + local_off);
      logic [7:0] cooked;
      assign cooked = computed(raw_in);

      always @(posedge clk) begin
        scoped_chk u_sc(clk, en, cooked);
      end
    endmodule

    module top;
      logic clk = 1'b0;
      logic en = 1'b0;
      logic [7:0] in_a = 8'd5;   // (5 + 10) * 2 + 5 = 35 (>= 20 -> PASS)
      logic [7:0] in_b = 8'd0;   // (0 + 10) * 2 + 5 = 25 (>= 20 -> PASS)
      always #5 clk = ~clk;

      sub_unit u_a(.clk(clk), .en(en), .raw_in(in_a));
      sub_unit u_b(.clk(clk), .en(en), .raw_in(in_b));

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // Disable u_b's checker instance via hierarchical $assertoff!
        $assertoff(0, top.u_b);
        en = 1'b1;
        tick();
        en = 1'b0;
        tick();
        $display("COOKED a=%0d b=%0d", u_a.cooked, u_b.cooked);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("COOKED a=35 b=25"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(CountOutcomes(*res, "u_a.u_sc.a_chk", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "u_a.u_sc.a_chk", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "u_b.u_sc.a_chk", AssertionOutcome::kPass), 0u);
}

}  // namespace
