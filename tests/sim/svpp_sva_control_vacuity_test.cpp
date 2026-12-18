/// @file svpp_sva_control_vacuity_test.cpp
/// @brief IEEE 1800-2023 §20.11 Runtime Assertion Control, §16.14.8 Vacuity Accounting,
///        and §16.4 Deferred Immediate Assertions comprehensive scenario verification:
///        - `$asserton`/`$assertoff`/`$assertkill`/`$assertpasson`/`$assertpassoff`/
///          `$assertfailon`/`$assertfailoff`/`$assertnonvacuouson`/`$assertvacuousoff`
///        - `$assertcontrol` filtered by `control_type`, `assertion_type`, `directive_type`,
///          `levels`, and hierarchical scopes/labels
///        - Vacuous vs. non-vacuous pass accounting & overlapping attempts
///        - Deferred `#0` and `final` assertions across reset, overlap, glitch, and hierarchy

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
  auto design = svpp::frontend::CompileString("sva_ctl_vacuity.sv", std::string(sv));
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
// 1. Runtime Assertion Control (`$asserton` / `$assertoff` / `$assertkill` /
//    `$assertpasson/off` / `$assertfailon/off`) — 4 Scenarios
// =============================================================================

TEST(SvppSvaRuntimeControlTest, AssertOnOffKillResetPowerCycle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic pwr_ok = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      int pass_act = 0;
      int fail_act = 0;

      always #5 clk = ~clk;

      p_req_ack: assert property (@(posedge clk) req |-> ##2 ack)
        pass_act = pass_act + 1;
        else fail_act = fail_act + 1;

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // Power-down / reset phase: disable assertions so req=1 without ack does not fail.
        $assertoff;
        $assertvacuousoff;
        pwr_ok = 1'b0;
        req = 1'b1; ack = 1'b0;
        tick(); tick();
        req = 1'b0; tick();

        // Power-up phase: re-enable monitoring; verify 1 clean pass.
        pwr_ok = 1'b1;
        $asserton;
        req = 1'b1; tick();
        req = 1'b0; tick();
        ack = 1'b1; tick();
        ack = 1'b0; tick();

        // Sudden power drop mid-flight: $assertkill aborts in-flight attempt with zero fail!
        req = 1'b1; tick();
        req = 1'b0;
        #1;
        pwr_ok = 1'b0;
        $assertkill;
        tick(); tick();

        // Power recovery: $asserton re-enables; deliberate failure must be caught.
        pwr_ok = 1'b1;
        $asserton;
        req = 1'b1; tick();
        req = 1'b0; tick(); tick(); tick();
        $display("RES p=%0d f=%0d", pass_act, fail_act);
        $finish;
      end
    endmodule
  )sv";

  for (auto backend : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    auto res = CompileAndRun(kSv, backend);
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("RES p=1 f=1"), std::string::npos) << res->stdout_text;
    const auto st = FindStats(*res, "p_req_ack");
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->nonvacuous_pass_count, 1u);
    EXPECT_EQ(st->fail_count, 1u);
    EXPECT_EQ(st->killed_count, 1u);
    EXPECT_EQ(res->assertions_killed, 1u);
  }
}

TEST(SvppSvaRuntimeControlTest, AssertOnOffKillOverlappingAttempts) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      int pass_cnt = 0;
      int fail_cnt = 0;

      always #5 clk = ~clk;

      p_pipe: assert property (@(posedge clk) req |-> ##2 ack)
        pass_cnt = pass_cnt + 1;
        else fail_cnt = fail_cnt + 1;

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        $assertvacuousoff;
        // Cycle 1 & 2: spawn 2 overlapping in-flight attempts.
        req = 1'b1; tick();
        req = 1'b1; tick();
        // Call $assertoff: must NOT abort the 2 in-flight attempts, MUST block cycle 3 start!
        $assertoff;
        req = 1'b1; ack = 1'b1; tick();  // Attempt 1 PASSES; cycle 3 attempt NOT started!
        req = 1'b0; ack = 1'b0; tick();  // Attempt 2 FAILS (ack=0)!
        tick();                          // Cycle 3 would have failed here if started!

        // Re-enable, start 2 overlapping attempts, then $assertkill aborts BOTH!
        $asserton;
        req = 1'b1; tick();
        req = 1'b1; tick();
        $assertkill;
        req = 1'b0; ack = 1'b0; tick(); tick();
        $display("OVL p=%0d f=%0d", pass_cnt, fail_cnt);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("OVL p=1 f=1"), std::string::npos) << res->stdout_text;
  const auto st = FindStats(*res, "p_pipe");
  ASSERT_TRUE(st.has_value());
  EXPECT_EQ(st->nonvacuous_pass_count, 1u);
  EXPECT_EQ(st->fail_count, 1u);
  EXPECT_EQ(st->killed_count, 2u);
}

TEST(SvppSvaRuntimeControlTest, AssertOnOffKillZeroDelayGlitch) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic a = 1'b0;
      logic b = 1'b0;
      int pass_act = 0;
      int fail_act = 0;

      always #5 clk = ~clk;

      p_act: assert property (@(posedge clk) a |-> b)
        pass_act = pass_act + 1;
        else fail_act = fail_act + 1;

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        $assertvacuousoff;
        // Suppress pass/fail action blocks via $assertpassoff/$assertfailoff.
        $assertpassoff;
        $assertfailoff;
        // Zero-delay toggle glitch before edge must settle to a=1, b=1.
        a = 1'b1; b = 1'b0; #0; b = 1'b1;
        tick();  // Pass #1 (counted, action suppressed)
        a = 1'b1; b = 1'b0;
        tick();  // Fail #1 (counted, action suppressed)

        // Re-enable pass/fail actions cleanly.
        $assertpasson;
        $assertvacuousoff;
        $assertfailon;
        a = 1'b1; b = 1'b1;
        tick();  // Pass #2 (counted + action runs)
        a = 1'b1; b = 1'b0;
        tick();  // Fail #2 (counted + action runs)
        a = 1'b0; tick();
        $display("ACT p=%0d f=%0d", pass_act, fail_act);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("ACT p=1 f=1"), std::string::npos) << res->stdout_text;
  const auto st = FindStats(*res, "p_act");
  ASSERT_TRUE(st.has_value());
  EXPECT_EQ(st->nonvacuous_pass_count, 2u);
  EXPECT_EQ(st->fail_count, 2u);
  EXPECT_EQ(st->pass_action_count, 1u);
  EXPECT_EQ(st->fail_action_count, 1u);
}

TEST(SvppSvaRuntimeControlTest, AssertOnOffKillScopedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module leaf(input logic clk, input logic bad);
      p_leaf: assert property (@(posedge clk) !bad);
    endmodule

    module mid(input logic clk, input logic bad);
      p_mid: assert property (@(posedge clk) !bad);
      leaf u_leaf(.clk(clk), .bad(bad));
    endmodule

    module top;
      logic clk = 1'b0;
      logic bad = 1'b0;
      always #5 clk = ~clk;

      p_top: assert property (@(posedge clk) !bad);
      mid u_m0(.clk(clk), .bad(bad));
      mid u_m1(.clk(clk), .bad(bad));

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // Phase 1: levels=1 on u_m0 disables ONLY u_m0.p_mid (NOT u_m0.u_leaf.p_leaf!).
        // levels=0 on u_m1 disables BOTH u_m1.p_mid AND u_m1.u_leaf.p_leaf!
        $assertoff(1, u_m0);
        $assertoff(0, u_m1);
        bad = 1'b1;
        tick();  // Fails: p_top (1), u_m0.u_leaf.p_leaf (1). Suppressed: u_m0.p_mid, u_m1.*

        // Phase 2: re-enable all, then $assertoff(2, top) disables top + mid (NOT leaf!).
        $asserton;
        $assertoff(2, top);
        tick();  // Fails: u_m0.u_leaf.p_leaf (2nd), u_m1.u_leaf.p_leaf (1st).
        bad = 1'b0;
        tick();
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "top.p_top", AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_m0.p_mid", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_m0.u_leaf.p_leaf", AssertionOutcome::kFail), 2u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_m1.p_mid", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_m1.u_leaf.p_leaf", AssertionOutcome::kFail), 1u);
}

// =============================================================================
// 2. Filtered `$assertcontrol` — 4 Scenarios
// =============================================================================

TEST(SvppSvaRuntimeControlTest, AssertControlFilteredResetPowerCycle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic bad = 1'b0;
      always #5 clk = ~clk;

      p_locked: assert property (@(posedge clk) !bad);
      p_free: assert property (@(posedge clk) !bad);

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // Lock p_locked (control_type=1), then try to disable all concurrent asserts (4, 1, 1, 0).
        $assertcontrol(1, 1, 1, 0, top.p_locked);
        $assertcontrol(4, 1, 1, 0);
        bad = 1'b1;
        tick();  // p_locked stays ON -> fails (1); p_free is OFF -> 0 fails!

        // Unlock p_locked (control_type=2), turn it OFF (4), turn p_free ON (3).
        $assertcontrol(2, 1, 1, 0, top.p_locked);
        $assertcontrol(4, 1, 1, 0, top.p_locked);
        $assertcontrol(3, 1, 1, 0, top.p_free);
        tick();  // p_locked is OFF -> still 1 fail; p_free is ON -> 1 fail!
        bad = 1'b0;
        tick();
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "p_locked", AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "p_free", AssertionOutcome::kFail), 1u);
}

TEST(SvppSvaRuntimeControlTest, AssertControlFilteredOverlappingAttempts) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      always #5 clk = ~clk;

      d_assert: assert property (@(posedge clk) req |-> ##1 ack);
      d_assume: assume property (@(posedge clk) req |-> ##1 ack);
      d_cover:  cover property  (@(posedge clk) req ##1 ack);

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // Disable ONLY `assert` directive (dtype=1); `cover` (2) and `assume` (4) remain active!
        $assertcontrol(4, 1, 1, 0);
        req = 1'b1; ack = 1'b0; tick();  // Start attempt A (assert OFF; assume/cover ON)
        req = 1'b1; ack = 1'b1; tick();  // Attempt A passes/covers; start attempt B
        req = 1'b0; ack = 1'b0; tick();  // Attempt B fails assume (1), assert still 0!

        // Re-enable assert (3, 1, 1, 0), disable cover (4, 1, 2, 0).
        $assertcontrol(3, 1, 1, 0);
        $assertcontrol(4, 1, 2, 0);
        req = 1'b1; ack = 1'b0; tick();
        req = 1'b0; ack = 1'b1; tick();  // assert PASS (1), assume PASS (2), cover stays 1!
        ack = 1'b0; tick();
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "d_assert", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcomes(*res, "d_assert", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "d_assume", AssertionOutcome::kPass), 2u);
  EXPECT_EQ(CountOutcomes(*res, "d_assume", AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "d_cover", AssertionOutcome::kCover), 1u);
}

TEST(SvppSvaRuntimeControlTest, AssertControlFilteredZeroDelayGlitch) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic ok = 1'b0;
      always #5 clk = ~clk;

      p_conc: assert property (@(posedge clk) ok);

      initial begin
        // Disable concurrent (1) and simple immediate (2), leaving deferred #0 (4) and final (8) ON.
        $assertcontrol(4, 3, 1, 0);
        #1;
        imm_chk: assert (ok);         // suppressed (simple immediate OFF)
        def0_chk: assert #0 (ok);     // queued in Observed
        deff_chk: assert final (ok);  // queued in Postponed
        // Kill ONLY observed deferred #0 (atype=4) before Observed region runs!
        $assertcontrol(5, 4, 1, 0);
        @(posedge clk);               // p_conc suppressed (concurrent OFF)
        #1;
        // Re-enable simple immediate (2) and verify it fires now!
        $assertcontrol(3, 2, 1, 0);
        imm_chk2: assert (ok);
        #1;
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "p_conc", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "imm_chk", AssertionOutcome::kFail), 1u);  // only imm_chk2
  EXPECT_EQ(CountOutcomes(*res, "def0_chk", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "def0_chk", AssertionOutcome::kDisabled), 1u);
  EXPECT_EQ(CountOutcomes(*res, "deff_chk", AssertionOutcome::kFail), 1u);
}

TEST(SvppSvaRuntimeControlTest, AssertControlFilteredScopedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module unit_blk(input logic clk, input logic bad);
      a_u: assert property (@(posedge clk) !bad);
      c_u: cover property  (@(posedge clk) bad);
    endmodule

    module cluster(input logic clk, input logic bad);
      a_c: assert property (@(posedge clk) !bad);
      unit_blk u_sub(.clk(clk), .bad(bad));
    endmodule

    module top;
      logic clk = 1'b0;
      logic bad = 1'b0;
      always #5 clk = ~clk;

      cluster u_c0(.clk(clk), .bad(bad));
      cluster u_c1(.clk(clk), .bad(bad));

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // Disable ONLY assert (dtype=1) in u_c0 with levels=1 (u_c0.a_c OFF; u_c0.u_sub.a_u ON).
        // Disable ONLY cover (dtype=2) in u_c1 with levels=0 (u_c1.u_sub.c_u OFF; u_c1.*.a_* ON).
        $assertcontrol(4, 1, 1, 1, top.u_c0);
        $assertcontrol(4, 1, 2, 0, top.u_c1);
        bad = 1'b1;
        tick();
        bad = 1'b0;
        tick();
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "top.u_c0.a_c", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_c0.u_sub.a_u", AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_c0.u_sub.c_u", AssertionOutcome::kCover), 1u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_c1.a_c", AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_c1.u_sub.a_u", AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_c1.u_sub.c_u", AssertionOutcome::kCover), 0u);
}

// =============================================================================
// 3. Vacuity vs. Non-Vacuous Pass Accounting & Overlapping Attempts — 4 Scenarios
// =============================================================================

TEST(SvppSvaRuntimeControlTest, VacuityNonvacuousCountsResetPowerCycle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst_n = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      always #5 clk = ~clk;

      p_ovl:    assert property (@(posedge clk) disable iff (!rst_n) req |-> ack);
      p_nonovl: assert property (@(posedge clk) disable iff (!rst_n) req |=> ack);
      p_impl:   assert property (@(posedge clk) disable iff (!rst_n) req implies ack);
      p_dblnot: assert property (@(posedge clk) disable iff (!rst_n) not (not (req |-> ack)));

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // 2 cycles under reset: disabled, not vacuous/nonvacuous.
        rst_n = 1'b0; req = 1'b0; ack = 1'b0;
        tick(); tick();

        // Release reset: 2 idle cycles (vacuous) + 1 active cycle (non-vacuous) + 1 idle cycle.
        rst_n = 1'b1;
        req = 1'b0; ack = 1'b0; tick();  // vacuous #1
        req = 1'b0; ack = 1'b0; tick();  // vacuous #2
        req = 1'b1; ack = 1'b1; tick();  // non-vacuous for p_ovl/p_impl/p_dblnot; starts p_nonovl
        req = 1'b0; ack = 1'b1; tick();  // vacuous #3 for p_ovl/p_impl/p_dblnot; non-vacuous for p_nonovl
        ack = 1'b0;
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const auto s_ovl = FindStats(*res, "p_ovl");
  const auto s_nonovl = FindStats(*res, "p_nonovl");
  const auto s_impl = FindStats(*res, "p_impl");
  const auto s_dblnot = FindStats(*res, "p_dblnot");
  ASSERT_TRUE(s_ovl.has_value());
  ASSERT_TRUE(s_nonovl.has_value());
  ASSERT_TRUE(s_impl.has_value());
  ASSERT_TRUE(s_dblnot.has_value());

  EXPECT_EQ(s_ovl->nonvacuous_pass_count, 1u);
  EXPECT_EQ(s_ovl->vacuous_pass_count, 3u);
  EXPECT_EQ(s_nonovl->nonvacuous_pass_count, 1u);
  EXPECT_EQ(s_nonovl->vacuous_pass_count, 3u);
  EXPECT_EQ(s_impl->nonvacuous_pass_count, 1u);
  EXPECT_EQ(s_impl->vacuous_pass_count, 3u);
  EXPECT_EQ(s_dblnot->nonvacuous_pass_count, 1u);
  EXPECT_EQ(s_dblnot->vacuous_pass_count, 3u);
  EXPECT_EQ(res->assertions_failed, 0u);
}

TEST(SvppSvaRuntimeControlTest, VacuityNonvacuousCountsOverlappingAttempts) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      int act_default = 0;
      int act_nonvac = 0;
      always #5 clk = ~clk;

      p_def: assert property (@(posedge clk) req |-> ##2 ack)
        act_default = act_default + 1;
      p_nv:  assert property (@(posedge clk) req |-> ##2 ack)
        act_nonvac = act_nonvac + 1;

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // Disable vacuous pass actions on p_nv only; leave p_def default (all pass actions ON).
        $assertvacuousoff(0, top.p_nv);

        // 2 idle cycles (vacuous), then 2 overlapping active reqs, then 2 acks!
        req = 1'b0; ack = 1'b0; tick();  // vacuous 1
        req = 1'b0; ack = 1'b0; tick();  // vacuous 2
        req = 1'b1; ack = 1'b0; tick();  // start txn 1
        req = 1'b1; ack = 1'b0; tick();  // start txn 2 (overlapping!)
        req = 1'b0; ack = 1'b1; tick();  // vacuous 3 + txn 1 non-vacuous pass!
        req = 1'b0; ack = 1'b1; tick();  // vacuous 4 + txn 2 non-vacuous pass!

        // Test $assertpassoff followed by $assertnonvacuouson on p_nv:
        // must re-enable ONLY non-vacuous pass actions, NOT vacuous ones!
        $assertpassoff(0, top.p_nv);
        $assertnonvacuouson(0, top.p_nv);
        req = 1'b0; ack = 1'b0; tick();  // vacuous 5 (suppressed on p_nv)
        req = 1'b1; ack = 1'b0; tick();  // start txn 3
        req = 1'b0; ack = 1'b0; tick();  // vacuous 6 (suppressed on p_nv)
        req = 1'b0; ack = 1'b1; tick();  // vacuous 7 + txn 3 non-vacuous pass (runs on p_nv!)
        $display("VAC def=%0d nv=%0d", act_default, act_nonvac);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // 7 vacuous + 3 non-vacuous: p_def runs pass action 10 times; p_nv runs pass action 3 times!
  EXPECT_NE(res->stdout_text.find("VAC def=10 nv=3"), std::string::npos) << res->stdout_text;
  const auto s_nv = FindStats(*res, "p_nv");
  ASSERT_TRUE(s_nv.has_value());
  EXPECT_EQ(s_nv->nonvacuous_pass_count, 3u);
  EXPECT_EQ(s_nv->vacuous_pass_count, 7u);
  EXPECT_EQ(s_nv->pass_action_count, 3u);
}

TEST(SvppSvaRuntimeControlTest, VacuityNonvacuousCountsZeroDelayGlitch) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      logic alt = 1'b0;
      always #5 clk = ~clk;

      p_glitch: assert property (@(posedge clk) req |-> ack);
      // `(vacuous) or (nonvacuous)` must classify as NON-VACUOUS per IEEE §16.14.8!
      p_or_nv:  assert property (@(posedge clk) (req |-> ack) or alt);

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        // Cycle 1: zero-delay glitch on req before edge (0->1->0) => Preponed sees req=0 (vacuous).
        req = 1'b1; #0; req = 1'b0; alt = 1'b0;
        tick();
        // Cycle 2: req=0 (vacuous LHS), alt=1 (non-vacuous RHS) => p_or_nv is NON-VACUOUS!
        req = 1'b0; alt = 1'b1;
        tick();
        // Cycle 3: req=1, ack=1 => non-vacuous for both.
        req = 1'b1; ack = 1'b1; alt = 1'b0;
        tick();
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const auto sg = FindStats(*res, "p_glitch");
  const auto so = FindStats(*res, "p_or_nv");
  ASSERT_TRUE(sg.has_value());
  ASSERT_TRUE(so.has_value());
  EXPECT_EQ(sg->vacuous_pass_count, 2u);
  EXPECT_EQ(sg->nonvacuous_pass_count, 1u);
  EXPECT_EQ(so->vacuous_pass_count, 1u);
  EXPECT_EQ(so->nonvacuous_pass_count, 2u);
}

TEST(SvppSvaRuntimeControlTest, VacuityNonvacuousCountsScopedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module lane(input logic clk, input logic en, input logic ok, output int p_acts);
      initial p_acts = 0;
      a_lane: assert property (@(posedge clk) en |-> ok)
        p_acts = p_acts + 1;
    endmodule

    module top;
      logic clk = 1'b0;
      logic en = 1'b0;
      logic ok = 1'b1;
      int pa0, pa1;
      always #5 clk = ~clk;

      lane u_l0(.clk(clk), .en(en), .ok(ok), .p_acts(pa0));
      lane u_l1(.clk(clk), .en(en), .ok(ok), .p_acts(pa1));

      task automatic tick();
        @(negedge clk);
      endtask

      initial begin
        $assertvacuousoff(1, top.u_l0);
        en = 1'b0; tick(); tick();  // 2 vacuous cycles
        en = 1'b1; tick();          // 1 non-vacuous cycle
        en = 1'b0; tick();          // 1 vacuous cycle
        $display("SCOPED pa0=%0d pa1=%0d", pa0, pa1);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("SCOPED pa0=1 pa1=4"), std::string::npos) << res->stdout_text;
  const auto s0 = FindStats(*res, "u_l0.a_lane");
  const auto s1 = FindStats(*res, "u_l1.a_lane");
  ASSERT_TRUE(s0.has_value());
  ASSERT_TRUE(s1.has_value());
  EXPECT_EQ(s0->vacuous_pass_count, 3u);
  EXPECT_EQ(s0->nonvacuous_pass_count, 1u);
  EXPECT_EQ(s0->pass_action_count, 1u);
  EXPECT_EQ(s1->vacuous_pass_count, 3u);
  EXPECT_EQ(s1->nonvacuous_pass_count, 1u);
  EXPECT_EQ(s1->pass_action_count, 4u);
}

// =============================================================================
// 4. Deferred Immediate Assertions (`assert #0` & `assert final`) — 4 Scenarios
// =============================================================================

TEST(SvppSvaRuntimeControlTest, DeferredZeroAndFinalResetPowerCycle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic rst_n = 1'b0;
      logic [3:0] a = 4'd0;
      logic [3:0] b = 4'd0;
      int f0 = 0;
      int ff = 0;

      always_comb begin
        d0_rst: assert #0 (a == b) else f0 = f0 + 1;
        df_rst: assert final (a == b) else ff = ff + 1;
      end

      initial begin
        // During reset/power-off: suppress deferred assertions via $assertoff.
        $assertoff;
        rst_n = 1'b0;
        #2; a = 4'd2; b = 4'd3;
        #2;
        // Release reset and re-enable with matching values -> pass cleanly.
        $asserton;
        rst_n = 1'b1;
        a = 4'd5; b = 4'd5;
        #2;
        // Real post-reset mismatch -> both #0 and final fail once!
        a = 4'd6; b = 4'd7;
        #2;
        $display("DEFRST f0=%0d ff=%0d", f0, ff);
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("DEFRST f0=1 ff=1"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(CountOutcomes(*res, "d0_rst", AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "df_rst", AssertionOutcome::kFail), 1u);
}

TEST(SvppSvaRuntimeControlTest, DeferredZeroAndFinalOverlappingAttempts) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [3:0] bus_a = 4'b1111;
      logic [3:0] bus_b = 4'b1111;
      assign bus_b = bus_a;

      // Procedural loop queues 4 overlapping deferred assertions per activation;
      // delta 1 glitch flushes all 4, delta 2 settles all 4 to PASS!
      always_comb begin
        for (int i = 0; i < 4; i = i + 1) begin
          d0_lane: assert #0 (bus_a[i] == bus_b[i]);
          df_lane: assert final (bus_a[i] == bus_b[i]);
        end
      end

      initial begin
        #5;
        bus_a = 4'b1010;  // glitch delta 1 -> flushed -> delta 2 passes all 4!
        #5;
        bus_a = 4'b0101;
        #5;
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "d0_lane", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "df_lane", AssertionOutcome::kFail), 0u);
  EXPECT_GE(CountOutcomes(*res, "d0_lane", AssertionOutcome::kPass), 12u);
  EXPECT_GE(CountOutcomes(*res, "df_lane", AssertionOutcome::kPass), 12u);
}

TEST(SvppSvaRuntimeControlTest, DeferredZeroAndFinalZeroDelayGlitch) {
  constexpr std::string_view kSv = R"sv(
    program rx_fix(input logic trig, output logic [7:0] fixed_val);
      initial begin
        fixed_val = 8'd0;
        @(posedge trig);
        fixed_val = 8'd99;
      end
    endprogram

    module top;
      logic [7:0] src = 8'd0;
      logic [7:0] lag = 8'd0;
      logic trig = 1'b0;
      logic [7:0] fixed_val;
      assign lag = src;

      rx_fix u_fix(.trig(trig), .fixed_val(fixed_val));

      always_comb begin
        d0_g: assert #0 (src == lag) else $display("BAD_D0=%0d", src);
        df_g: assert final (src == lag) else $display("BAD_DF=%0d", src);
      end

      always_comb begin
        if (trig) begin
          d0_rx: assert #0 (src == fixed_val) else $display("RX_D0_FAIL src=%0d", src);
          df_rx: assert final (src == fixed_val) else $display("RX_DF_FAIL src=%0d", src);
        end
      end

      initial begin
        #5;
        src = 8'd42;  // pure delta glitch -> flushed for both #0 and final!
        #5;
        src = 8'd99;
        trig = 1'b1;  // Reactive fixes fixed_val after Observed: #0 fails, final passes!
        #5;
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "d0_g", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "df_g", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "d0_rx", AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "df_rx", AssertionOutcome::kFail), 0u);
  EXPECT_NE(res->stdout_text.find("RX_D0_FAIL src=99"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("RX_DF_FAIL"), std::string::npos) << res->stdout_text;
}

TEST(SvppSvaRuntimeControlTest, DeferredZeroAndFinalScopedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module sub_blk(input logic trig, input logic ok);
      always @(posedge trig) begin
        s_d0: assert #0 (ok);
        s_df: assert final (ok);
      end
    endmodule

    module top;
      logic trig = 1'b0;
      logic ok = 1'b0;

      sub_blk u_a(.trig(trig), .ok(ok));
      sub_blk u_b(.trig(trig), .ok(ok));

      initial begin
        // Disable ONLY observed deferred #0 (atype=4) inside u_b; keep u_b's final (8) & all u_a ON.
        $assertcontrol(4, 4, 1, 0, top.u_b);
        #5; trig = 1'b1;
        #5; trig = 1'b0;
        $finish;
      end
    endmodule
  )sv";

  auto res = CompileAndRun(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcomes(*res, "top.u_a.s_d0", AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_a.s_df", AssertionOutcome::kFail), 1u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_b.s_d0", AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "top.u_b.s_df", AssertionOutcome::kFail), 1u);
}

}  // namespace
