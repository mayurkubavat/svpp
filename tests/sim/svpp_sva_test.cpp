/// @file svpp_sva_test.cpp
/// @brief Comprehensive IEEE 1800-2023 §16 SVA Runtime Monitor test suite:
///   - Immediate `assert` / `assume` / `cover` with pass/fail action blocks & labels
///   - Concurrent `assert property` / `assume property` / `cover property`
///   - Named `property ... endproperty` & `sequence ... endsequence` (with formal args)
///   - `disable iff`, overlapping `|->`, non-overlapping `|=>`, `##N`, `##[m:n]`
///   - Sampled-value functions `$past`, `$rose`, `$fell`, `$stable`
///   - Structured `AssertionEvent` emission into `RunResult` and `WaveDb`

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/checkpoint.hpp"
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

TEST(SvppSvaTest, SparseSvaHistoryZeroArrayCopyWithLargeMemAndVifPast) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    interface bus_if;
      logic [15:0] sig;
    endinterface

    module top;
      logic clk = 1'b0;
      logic [63:0] mem [0:65535];
      logic [15:0] cnt = 16'd7;
      logic [15:0] hold_sig = 16'h55aa;
      logic flag = 1'b0;
      int tick = 0;

      bus_if u_bus();
      virtual bus_if vif;

      // Initial fallback at tick 1 (before any prior clock tick): $past returns t=0 init (7).
      p_init_fallback: assert property (@(posedge clk) (tick == 1) |-> ($past(cnt, 4) == 16'd7));
      // 4-cycle $past across 100 clocks.
      p_past4: assert property (@(posedge clk) (tick >= 5) |-> ($past(cnt, 4) == cnt - 16'd4));
      // Nested $past($past(cnt, 1), 1) == cnt - 2.
      p_nested_past: assert property (
          @(posedge clk) (tick >= 3) |-> ($past($past(cnt, 1), 1) == cnt - 16'd2));
      // $rose & $stable.
      p_rose_flag: assert property (@(posedge clk) (tick == 2) |-> $rose(flag));
      p_stable_hold: assert property (@(posedge clk) (tick >= 2) |-> $stable(hold_sig));
      // Virtual interface signal read inside $past(vif.sig, 2).
      p_vif_past2: assert property (
          @(posedge clk) (tick >= 3) |-> ($past(vif.sig, 2) == (cnt - 16'd2) * 16'd3));

      initial begin
        vif = u_bus;
        u_bus.sig = 16'd21;
        mem[0] = 64'hdead_beef_cafe_babe;
        for (int i = 1; i <= 100; ++i) begin
          tick = i;
          cnt = 16'(i + 10);
          u_bus.sig = 16'((i + 10) * 3);
          flag = (i >= 2);
          #5 clk = 1'b1;
          #5 clk = 1'b0;
        end
        #1;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_sparse_large_mem.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_GT(res->assertions_passed, 300u);

  const auto hs = kernel.HistoryStats();
  EXPECT_TRUE(hs.needs_preponed_signals);
  EXPECT_FALSE(hs.needs_preponed_arrays);
  EXPECT_EQ(hs.preponed_array_count, 0u);
  EXPECT_TRUE(hs.needs_sampled_history);
  EXPECT_TRUE(hs.sva_initial_snapshot_allocated);
  EXPECT_EQ(hs.sva_initial_snapshot_arrays, 0u);
  EXPECT_FALSE(hs.sva_initial_snapshot_full_fallback);
  EXPECT_FALSE(hs.sva_history_any_full_fallback);
  EXPECT_EQ(hs.sva_history_max_arrays, 0u);
  EXPECT_EQ(hs.sva_tracked_history_clocks, 1u);
  // Exact max depth across assertions is 4 -> never keeps 64 full snapshots.
  EXPECT_LE(hs.sva_history_total_snapshots, 4u);
}

TEST(SvppSvaTest, SparseSvaHistoryWithSmallArrayNeverCopiesLargeSram) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      logic clk = 1'b0;
      logic [63:0] mem [0:65535];
      logic [7:0] small_arr [0:3];
      int idx = 0;
      int tick = 0;

      p_arr_past2: assert property (
          @(posedge clk) (tick >= 3) |-> ($past(small_arr[idx], 2) == 8'((tick - 2) + ((tick - 2) % 4))));

      initial begin
        for (int k = 0; k < 4; ++k) small_arr[k] = 8'h00;
        mem[0] = 64'h1234_5678_9abc_def0;
        for (int i = 1; i <= 20; ++i) begin
          tick = i;
          idx = i % 4;
          for (int k = 0; k < 4; ++k) small_arr[k] = 8'(i + k);
          #5 clk = 1'b1;
          #5 clk = 1'b0;
        end
        #1;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_sparse_small_arr.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_EQ(res->assertions_passed, 18u);

  const auto hs = kernel.HistoryStats();
  EXPECT_TRUE(hs.needs_sampled_history);
  EXPECT_TRUE(hs.sva_initial_snapshot_allocated);
  EXPECT_EQ(hs.sva_initial_snapshot_arrays, 1u);
  EXPECT_EQ(hs.sva_history_max_arrays, 1u);
  EXPECT_FALSE(hs.sva_initial_snapshot_full_fallback);
  EXPECT_FALSE(hs.sva_history_any_full_fallback);
  EXPECT_LE(hs.sva_history_total_snapshots, 2u);
}

TEST(SvppSvaTest, NoSampledHistoryAllocatesZeroInitialSnapshot) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      logic clk = 1'b0;
      logic [63:0] mem [0:65535];
      logic req = 1'b0;
      logic ack = 1'b0;

      p_plain: assert property (@(posedge clk) req |-> ack);

      initial begin
        mem[0] = 64'h1;
        for (int i = 0; i < 10; ++i) begin
          req = 1'b1;
          ack = 1'b1;
          #5 clk = 1'b1;
          #5 clk = 1'b0;
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_no_history.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_EQ(res->assertions_passed, 10u);

  const auto hs = kernel.HistoryStats();
  EXPECT_FALSE(hs.needs_preponed_arrays);
  EXPECT_EQ(hs.preponed_array_count, 0u);
  EXPECT_FALSE(hs.needs_sampled_history);
  EXPECT_FALSE(hs.sva_initial_snapshot_allocated);
  EXPECT_EQ(hs.sva_tracked_history_clocks, 0u);
  EXPECT_EQ(hs.sva_history_total_snapshots, 0u);
}

TEST(SvppSvaTest, PastInsideFixedArrayReadsHistoricalSnapshot) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      logic clk = 1'b0;
      logic [63:0] mem [0:65535];
      logic [7:0] small_arr [0:3];
      logic [7:0] probe = 8'hAA;
      int tick = 0;

      // On tick 3, 8'hAA is no longer in small_arr, but WAS in small_arr on tick 2.
      p_past_inside: assert property (
          @(posedge clk) (tick == 3) |-> $past(probe inside { small_arr }, 1));
      p_curr_not_inside: assert property (
          @(posedge clk) (tick == 3) |-> !(probe inside { small_arr }));

      initial begin
        mem[0] = 64'hCAFE_BABE;
        for (int k = 0; k < 4; ++k) small_arr[k] = 8'h00;
        // Tick 1: small_arr has {1,2,3,4}
        tick = 1;
        small_arr[0] = 8'h01; small_arr[1] = 8'h02; small_arr[2] = 8'h03; small_arr[3] = 8'h04;
        #5 clk = 1'b1; #5 clk = 1'b0;
        // Tick 2: small_arr contains 8'hAA
        tick = 2;
        small_arr[2] = 8'hAA;
        #5 clk = 1'b1; #5 clk = 1'b0;
        // Tick 3: overwrite small_arr so 8'hAA is gone in current cycle
        tick = 3;
        small_arr[2] = 8'h55;
        #5 clk = 1'b1; #5 clk = 1'b0;
        #1;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_past_inside_arr.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_EQ(res->assertions_passed, 2u);

  const auto hs = kernel.HistoryStats();
  EXPECT_EQ(hs.sva_initial_snapshot_arrays, 1u);
  EXPECT_EQ(hs.sva_history_max_arrays, 1u);
  EXPECT_FALSE(hs.sva_history_any_full_fallback);
}

TEST(SvppSvaTest, ExplicitElseFailActionTracksUnhandledCounter) {
  // 1. Handled immediate, deferred (#0 & final), concurrent, and multi-clock failures:
  //    assertions_failed increments, has_fail_action is true, assertions_failed_unhandled == 0.
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        logic clk1 = 1'b0;
        logic clk2 = 1'b0;
        logic a = 1'b0;
        logic b = 1'b0;
        int flag = 0;

        p_conc: assert property (@(posedge clk1) a |-> b) else flag = flag + 1;
        p_mc: assert property (@(posedge clk1) a |=> @(posedge clk2) b) else flag = flag + 10;

        initial begin
          assert (0) else flag = flag + 100;
          assert #0 (0) else flag = flag + 1000;
          assert final (0) else flag = flag + 10000;
          a = 1'b1;
          b = 1'b0;
          #5 clk1 = 1'b1;
          #5 clk1 = 1'b0;
          a = 1'b0;
          #5 clk2 = 1'b1;
          #5 clk2 = 1'b0;
          $display("FLAG=%0d", flag);
          $finish;
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("handled_asserts.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    svpp::sim::Kernel kernel(*design);
    const auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 5u);
    EXPECT_EQ(res->assertions_failed_unhandled, 0u);
    EXPECT_EQ(res->error_count, 0u);
    EXPECT_NE(res->stdout_text.find("FLAG=11111"), std::string::npos) << res->stdout_text;
    size_t fail_events = 0;
    for (const auto& ev : res->assertion_events) {
      if (ev.outcome == svpp::sim::AssertionOutcome::kFail) {
        ++fail_events;
        EXPECT_TRUE(ev.has_fail_action) << ev.label;
      }
    }
    EXPECT_EQ(fail_events, 5u);
  }

  // 2. Unhandled immediate, deferred, and concurrent failures increment unhandled count.
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        logic clk = 1'b0;
        p_unhandled: assert property (@(posedge clk) 0);
        initial begin
          assert (0);
          assert #0 (0);
          #5 clk = 1'b1;
          #5 $finish;
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("unhandled_asserts.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    svpp::sim::Kernel kernel(*design);
    const auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 3u);
    EXPECT_EQ(res->assertions_failed_unhandled, 3u);
    for (const auto& ev : res->assertion_events) {
      if (ev.outcome == svpp::sim::AssertionOutcome::kFail) {
        EXPECT_FALSE(ev.has_fail_action) << ev.label;
      }
    }
  }

  // 3. Handled assertion calling $error still records error_count > 0.
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        initial begin
          assert (0) else $error("boom");
          $finish;
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("handled_error.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    svpp::sim::Kernel kernel(*design);
    const auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 1u);
    EXPECT_EQ(res->assertions_failed_unhandled, 0u);
    EXPECT_EQ(res->error_count, 1u);
  }
}

TEST(SvppSvaTest, ExpectStrongEndOfSimAndEmptyElseFailActions) {
  // 1. Clocked `expect` with explicit `else` action (`DispatchSvaOutcome` handled).
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        logic clk = 1'b0;
        logic ack = 1'b0;
        int flag = 0;
        initial begin
          #5 clk = 1'b1;
          #5 clk = 1'b0;
          #5 $finish;
        end
        initial begin
          exp_handled: expect (@(posedge clk) ack) else flag = 1;
          $display("EXP_H_FLAG=%0d", flag);
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("expect_handled.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    svpp::sim::Kernel kernel(*design);
    const auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 1u);
    EXPECT_EQ(res->assertions_failed_unhandled, 0u);
    EXPECT_NE(res->stdout_text.find("EXP_H_FLAG=1"), std::string::npos) << res->stdout_text;
    ASSERT_EQ(res->assertion_events.size(), 1u);
    EXPECT_EQ(res->assertion_events[0].outcome, svpp::sim::AssertionOutcome::kFail);
    EXPECT_TRUE(res->assertion_events[0].has_fail_action);
  }

  // 2. Clocked `expect` without `else` action (`DispatchSvaOutcome` unhandled).
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        logic clk = 1'b0;
        logic ack = 1'b0;
        initial begin
          #5 clk = 1'b1;
          #5 clk = 1'b0;
          #5 $finish;
        end
        initial begin
          exp_unhandled: expect (@(posedge clk) ack);
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("expect_unhandled.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    svpp::sim::Kernel kernel(*design);
    const auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 1u);
    EXPECT_EQ(res->assertions_failed_unhandled, 1u);
    ASSERT_EQ(res->assertion_events.size(), 1u);
    EXPECT_EQ(res->assertion_events[0].outcome, svpp::sim::AssertionOutcome::kFail);
    EXPECT_FALSE(res->assertion_events[0].has_fail_action);
  }

  // 3. Unresolved strong concurrent assertion & unresolved strong `expect` at end-of-sim
  //    (`FinalizePendingSvaAtEndOfSim`) — handled vs unhandled.
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        logic clk = 1'b0;
        logic req = 1'b1;
        logic ack = 1'b0;
        int flag = 0;
        p_strong_h: assert property (@(posedge clk) req |-> s_eventually ack) else flag = flag + 1;
        initial begin
          exp_strong_h: expect (@(posedge clk) s_eventually ack) else flag = flag + 10;
        end
        initial begin
          #5 clk = 1'b1;
          #5 clk = 1'b0;
          #5 $finish;
        end
        final $display("FINAL_FLAG=%0d", flag);
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("strong_eos_handled.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    svpp::sim::Kernel kernel(*design);
    const auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 2u);
    EXPECT_EQ(res->assertions_failed_unhandled, 0u);
    EXPECT_NE(res->stdout_text.find("FINAL_FLAG=11"), std::string::npos) << res->stdout_text;
    size_t fails = 0;
    for (const auto& ev : res->assertion_events) {
      if (ev.outcome == svpp::sim::AssertionOutcome::kFail) {
        ++fails;
        EXPECT_TRUE(ev.has_fail_action) << ev.label;
      }
    }
    EXPECT_EQ(fails, 2u);
  }

  {
    constexpr std::string_view kSv = R"sv(
      module top;
        logic clk = 1'b0;
        logic req = 1'b1;
        logic ack = 1'b0;
        p_strong_u: assert property (@(posedge clk) req |-> s_eventually ack);
        initial begin
          exp_strong_u: expect (@(posedge clk) s_eventually ack);
        end
        initial begin
          #5 clk = 1'b1;
          #5 clk = 1'b0;
          #5 $finish;
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("strong_eos_unhandled.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    svpp::sim::Kernel kernel(*design);
    const auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 2u);
    EXPECT_EQ(res->assertions_failed_unhandled, 2u);
    size_t fails = 0;
    for (const auto& ev : res->assertion_events) {
      if (ev.outcome == svpp::sim::AssertionOutcome::kFail) {
        ++fails;
        EXPECT_FALSE(ev.has_fail_action) << ev.label;
      }
    }
    EXPECT_EQ(fails, 2u);
  }

  // 4. Empty `else ;` fail action explicitly handles failure (IEEE 1800-2023 §16.3).
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        initial begin
          assert (0) else ;
          $finish;
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("empty_else_assert.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    svpp::sim::Kernel kernel(*design);
    const auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 1u);
    EXPECT_EQ(res->assertions_failed_unhandled, 0u);
    ASSERT_EQ(res->assertion_events.size(), 1u);
    EXPECT_TRUE(res->assertion_events[0].has_fail_action);
  }
}

TEST(SvppSvaTest, CheckpointPreservesUnhandledAssertionCount) {
  const auto tag = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  const auto dir = std::filesystem::temp_directory_path() / ("svpp_sva_ckpt_" + tag);
  std::filesystem::create_directories(dir);

  // (a) Unhandled failure before save -> restored kernel keeps assertions_failed_unhandled == 1.
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        initial begin
          assert (0);
          #10;
          $finish;
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("ckpt_unhandled.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    const auto ckpt = dir / "unhandled.ckpt";
    {
      svpp::sim::Kernel k1(*design);
      ASSERT_TRUE(k1.RunUntil(5).has_value());
      ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
    }
    const auto meta = svpp::sim::InspectCheckpoint(ckpt);
    ASSERT_TRUE(meta.has_value()) << meta.error().Format();
    EXPECT_EQ(meta->version, 6u);

    svpp::sim::Kernel k2(*design);
    ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
    const auto res = k2.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 1u);
    EXPECT_EQ(res->assertions_failed_unhandled, 1u);
  }

  // (b) Handled `else` failure before save -> restored kernel keeps failed == 1, unhandled == 0.
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        int flag = 0;
        initial begin
          assert (0) else flag = 1;
          #10;
          $finish;
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("ckpt_handled.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    const auto ckpt = dir / "handled.ckpt";
    {
      svpp::sim::Kernel k1(*design);
      ASSERT_TRUE(k1.RunUntil(5).has_value());
      ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
    }
    svpp::sim::Kernel k2(*design);
    ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
    const auto res = k2.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 1u);
    EXPECT_EQ(res->assertions_failed_unhandled, 0u);
  }

  // (c) Clean checkpoint restored onto a dirty kernel resets assertions_failed_unhandled to 0.
  {
    constexpr std::string_view kSv = R"sv(
      module top;
        initial begin
          #2;
          assert (0);
          #8;
          $finish;
        end
      endmodule
    )sv";
    auto design = svpp::frontend::CompileString("ckpt_clean_restore.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    const auto ckpt_clean = dir / "clean.ckpt";

    svpp::sim::Kernel k(*design);
    ASSERT_TRUE(k.RunUntil(1).has_value());
    ASSERT_TRUE(k.SaveCheckpoint(ckpt_clean).has_value());
    ASSERT_TRUE(k.RunUntil(5).has_value());

    svpp::sim::RunResult dirty_summary;
    k.SyncRunResultSummary(dirty_summary);
    EXPECT_EQ(dirty_summary.assertions_failed, 1u);
    EXPECT_EQ(dirty_summary.assertions_failed_unhandled, 1u);

    ASSERT_TRUE(k.LoadCheckpoint(ckpt_clean).has_value());
    svpp::sim::RunResult restored_summary;
    k.SyncRunResultSummary(restored_summary);
    EXPECT_EQ(restored_summary.assertions_failed, 0u);
    EXPECT_EQ(restored_summary.assertions_failed_unhandled, 0u);
  }

  std::filesystem::remove_all(dir);
}

TEST(SvppSvaTest, RoseOfGatedPastAcrossLongDisabledGap) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      logic clk = 1'b0;
      // Initialize x=1 at t=0 so an erroneous fallback to sva_initial_snapshot would
      // produce prev=1 (hiding the 0->1 rise from tick 1 to tick 7!).
      logic x = 1'b1;
      logic en = 1'b0;
      int tick = 0;

      p_rose_gated: assert property (
          @(posedge clk) (tick == 8) |-> $rose($past(x, 1, en)));

      initial begin
        // Tick 1: enabled sample x=0
        tick = 1; x = 1'b0; en = 1'b1;
        #5 clk = 1'b1; #5 clk = 1'b0;
        // Ticks 2..6: 5 consecutive cycles with en=0 (must retain tick 1 in history!)
        for (int i = 2; i <= 6; ++i) begin
          tick = i; x = 1'b0; en = 1'b0;
          #5 clk = 1'b1; #5 clk = 1'b0;
        end
        // Tick 7: enabled sample x=1
        tick = 7; x = 1'b1; en = 1'b1;
        #5 clk = 1'b1; #5 clk = 1'b0;
        // Tick 8: en=0; current $past(x,1,en)==1 (tick 7), previous $past(x,1,en)==0 (tick 1)
        tick = 8; x = 1'b0; en = 1'b0;
        #5 clk = 1'b1; #5 clk = 1'b0;
        #1;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_rose_gated_past.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_EQ(res->assertions_passed, 1u);
}

TEST(SvppSvaTest, NestedGenerateFor2DSvaContextAndNamedDecls) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      logic clk = 1'b0;
      logic [1:0][1:0] req = '0;
      logic [1:0][1:0] ack = '0;
      logic [1:0] diag_ack = '0;
      logic [1:0][1:0] off_ack = '0;
      int pass_cnt [4];
      int fail_cnt [4];
      int cov_cnt  [4];
      int branch_fail [4];

      property p_mod_req_ack(logic r, logic a);
        @(posedge clk) r |-> a;
      endproperty

      for (genvar g_rec = 0; g_rec < 2; g_rec++) begin : gen_r
        sequence s_req_row;
          req[g_rec] != 2'b00;
        endsequence

        for (genvar g_oth = 0; g_oth < 2; g_oth++) begin : gen_o
          // 1. Direct nested generate-for assert with genvars in expression & pass/fail actions.
          a_inline: assert property (@(posedge clk) req[g_rec][g_oth] |-> ack[g_rec][g_oth]) begin
            pass_cnt[g_rec * 2 + g_oth]++;
            $display("PASS2D r=%0d o=%0d", g_rec, g_oth);
          end else begin
            fail_cnt[g_rec * 2 + g_oth]++;
            $error("FAIL2D r=%0d o=%0d", g_rec, g_oth);
          end

          // 2. Nested generate-for cover property with genvar action block.
          c_inline: cover property (@(posedge clk) req[g_rec][g_oth] && ack[g_rec][g_oth]) begin
            cov_cnt[g_rec * 2 + g_oth]++;
          end

          // 3. Branching generate-if with identically-named `property p_chk` (must not collide!).
          if (g_rec == g_oth) begin : gen_diag
            property p_chk;
              @(posedge clk) (s_req_row ##0 req[g_rec][g_oth]) |-> diag_ack[g_rec];
            endproperty
            a_branch: assert property (p_chk)
              else begin
                branch_fail[g_rec * 2 + g_oth]++;
                $display("DIAG_FAIL r=%0d o=%0d", g_rec, g_oth);
              end
          end else begin : gen_off
            property p_chk;
              @(posedge clk) req[g_rec][g_oth] |-> off_ack[g_rec][g_oth];
            endproperty
            a_branch: assert property (p_chk)
              else begin
                branch_fail[g_rec * 2 + g_oth]++;
                $display("OFF_FAIL r=%0d o=%0d", g_rec, g_oth);
              end
          end

          // 4. Module-level parameterized property invoked from nested generate-for.
          a_mod: assert property (p_mod_req_ack(req[g_rec][g_oth], ack[g_rec][g_oth]))
            else $display("MOD_FAIL r=%0d o=%0d", g_rec, g_oth);
        end
      end

      // 5. Unlabeled nested generate-for (no `begin : label`) with inline assert + $error.
      for (genvar u_rec = 0; u_rec < 2; u_rec++)
        for (genvar u_oth = 0; u_oth < 2; u_oth++)
          assert property (@(posedge clk) req[u_rec][u_oth] |-> ack[u_rec][u_oth])
            else $error("UNLABELED rec=%0d oth=%0d", u_rec, u_oth);

      initial begin
        $assertvacuousoff;
        for (int i = 0; i < 4; i++) begin
          pass_cnt[i] = 0;
          fail_cnt[i] = 0;
          cov_cnt[i] = 0;
          branch_fail[i] = 0;
        end

        // Cycle 1: (0,0) passes all; (0,1) fails a_inline, a_mod, and gen_off.p_chk;
        //          (1,0) fails a_inline and a_mod (off_ack[1][0]=1 passes gen_off.p_chk);
        //          (1,1) passes a_inline/a_mod, fails gen_diag.p_chk (diag_ack[1]=0).
        req[0][0] = 1'b1; ack[0][0] = 1'b1; diag_ack[0] = 1'b1;
        req[0][1] = 1'b1; ack[0][1] = 1'b0; off_ack[0][1] = 1'b0;
        req[1][0] = 1'b1; ack[1][0] = 1'b0; off_ack[1][0] = 1'b1;
        req[1][1] = 1'b1; ack[1][1] = 1'b1; diag_ack[1] = 1'b0;
        #5 clk = 1'b1; #5 clk = 1'b0;

        req = '0; ack = '0;
        #5 clk = 1'b1; #5 clk = 1'b0;
        #1;
        $display("P=%0d,%0d,%0d,%0d F=%0d,%0d,%0d,%0d C=%0d,%0d,%0d,%0d BF=%0d,%0d,%0d,%0d",
                 pass_cnt[0], pass_cnt[1], pass_cnt[2], pass_cnt[3],
                 fail_cnt[0], fail_cnt[1], fail_cnt[2], fail_cnt[3],
                 cov_cnt[0], cov_cnt[1], cov_cnt[2], cov_cnt[3],
                 branch_fail[0], branch_fail[1], branch_fail[2], branch_fail[3]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_nested_gen2d.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Verify all 16 generated assertions/covers have distinct hierarchical labels.
  std::set<std::string> labels;
  for (const auto& a : design->assertions) {
    labels.insert(a.label);
  }
  EXPECT_EQ(labels.size(), design->assertions.size());
  EXPECT_TRUE(labels.contains("top.gen_r[0].gen_o[0].a_inline"));
  EXPECT_TRUE(labels.contains("top.gen_r[0].gen_o[1].a_inline"));
  EXPECT_TRUE(labels.contains("top.gen_r[1].gen_o[0].a_inline"));
  EXPECT_TRUE(labels.contains("top.gen_r[1].gen_o[1].a_inline"));
  EXPECT_TRUE(labels.contains("top.gen_r[0].gen_o[0].gen_diag.a_branch"));
  EXPECT_TRUE(labels.contains("top.gen_r[0].gen_o[1].gen_off.a_branch"));
  EXPECT_TRUE(labels.contains("top.gen_r[1].gen_o[0].gen_off.a_branch"));
  EXPECT_TRUE(labels.contains("top.gen_r[1].gen_o[1].gen_diag.a_branch"));

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_NE(res->stdout_text.find("PASS2D r=0 o=0"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("PASS2D r=1 o=1"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("PASS2D r=0 o=1"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("PASS2D r=1 o=0"), std::string::npos) << res->stdout_text;

  EXPECT_NE(res->stdout_text.find("FAIL2D r=0 o=1"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("FAIL2D r=1 o=0"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("FAIL2D r=0 o=0"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("FAIL2D r=1 o=1"), std::string::npos) << res->stdout_text;

  EXPECT_NE(res->stdout_text.find("OFF_FAIL r=0 o=1"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("DIAG_FAIL r=1 o=1"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("OFF_FAIL r=1 o=0"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("DIAG_FAIL r=0 o=0"), std::string::npos) << res->stdout_text;

  EXPECT_NE(res->stdout_text.find("MOD_FAIL r=0 o=1"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("MOD_FAIL r=1 o=0"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("UNLABELED rec=0 oth=1"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("UNLABELED rec=1 oth=0"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("UNLABELED rec=0 oth=0"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("UNLABELED rec=1 oth=1"), std::string::npos) << res->stdout_text;

  EXPECT_NE(res->stdout_text.find("P=1,0,0,1 F=0,1,1,0 C=1,0,0,1 BF=0,1,0,1"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppSvaTest, NestedGenerateFor3DSvaContextPropagation) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      logic clk = 1'b0;
      logic [1:0][1:0][1:0] req3 = '0;
      logic [1:0][1:0][1:0] ack3 = '0;
      int pass3 [8];
      int fail3 [8];
      int cov3  [8];

      for (genvar gx = 0; gx < 2; gx++) begin : gen_x
        for (genvar gy = 0; gy < 2; gy++) begin : gen_y
          for (genvar gz = 0; gz < 2; gz++) begin : gen_z
            property p3;
              @(posedge clk) req3[gx][gy][gz] |-> ack3[gx][gy][gz];
            endproperty

            a3: assert property (p3) begin
              pass3[gx * 4 + gy * 2 + gz]++;
              $display("P3 %0d,%0d,%0d", gx, gy, gz);
            end else begin
              fail3[gx * 4 + gy * 2 + gz]++;
              $error("F3 %0d,%0d,%0d", gx, gy, gz);
            end

            c3: cover property (@(posedge clk) req3[gx][gy][gz] && ack3[gx][gy][gz]) begin
              cov3[gx * 4 + gy * 2 + gz]++;
            end
          end
        end
      end

      initial begin
        $assertvacuousoff;
        for (int i = 0; i < 8; i++) begin
          pass3[i] = 0;
          fail3[i] = 0;
          cov3[i] = 0;
        end

        // Pass cells: (0,0,0)=idx0, (1,1,0)=idx6, (1,1,1)=idx7
        // Fail cells: (0,1,1)=idx3, (1,0,1)=idx5
        req3[0][0][0] = 1'b1; ack3[0][0][0] = 1'b1;
        req3[0][1][1] = 1'b1; ack3[0][1][1] = 1'b0;
        req3[1][0][1] = 1'b1; ack3[1][0][1] = 1'b0;
        req3[1][1][0] = 1'b1; ack3[1][1][0] = 1'b1;
        req3[1][1][1] = 1'b1; ack3[1][1][1] = 1'b1;
        #5 clk = 1'b1; #5 clk = 1'b0;

        req3 = '0; ack3 = '0;
        #5 clk = 1'b1; #5 clk = 1'b0;
        #1;
        $display("P3A=%0d%0d%0d%0d%0d%0d%0d%0d F3A=%0d%0d%0d%0d%0d%0d%0d%0d C3A=%0d%0d%0d%0d%0d%0d%0d%0d",
                 pass3[0], pass3[1], pass3[2], pass3[3], pass3[4], pass3[5], pass3[6], pass3[7],
                 fail3[0], fail3[1], fail3[2], fail3[3], fail3[4], fail3[5], fail3[6], fail3[7],
                 cov3[0], cov3[1], cov3[2], cov3[3], cov3[4], cov3[5], cov3[6], cov3[7]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_nested_gen3d.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  std::set<std::string> labels;
  for (const auto& a : design->assertions) {
    labels.insert(a.label);
  }
  EXPECT_EQ(labels.size(), 16u);
  EXPECT_TRUE(labels.contains("top.gen_x[0].gen_y[1].gen_z[1].a3"));
  EXPECT_TRUE(labels.contains("top.gen_x[1].gen_y[0].gen_z[1].a3"));
  EXPECT_TRUE(labels.contains("top.gen_x[1].gen_y[1].gen_z[1].c3"));

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_EQ(res->assertions_failed, 2u);
  EXPECT_NE(res->stdout_text.find("P3 0,0,0"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("P3 1,1,0"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("P3 1,1,1"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("F3 0,1,1"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("F3 1,0,1"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("F3 0,0,0"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("P3A=10000011 F3A=00010100 C3A=10000011"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppSvaTest, GenerateSvaInnerCallerShadowingOuterCallee) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      logic clk = 1'b0;
      logic en = 1'b1;
      int mod_pass = 0;
      int mod_fail = 0;
      int out_pass = 0;
      int out_fail = 0;
      int local_sig_hits = 0;

      // Outer sequence shadowed by a local `logic s` inside `gen_shadow`.
      sequence s;
        @(posedge clk) en;
      endsequence

      property p_mod(logic x);
        @(posedge clk) x |-> en;
      endproperty

      for (genvar i = 0; i < 2; i++) begin : outer
        logic en = 1'b0;
        property p_outer(logic x);
          @(posedge clk) x |-> (en && (i == 1));
        endproperty

        for (genvar i = 0; i < 2; i++) begin : inner
          logic en = 1'b0;
          logic req = 1'b0;

          a_mod: assert property (p_mod(req))
            mod_pass++;
          else
            mod_fail++;

          a_out: assert property (p_outer(req && (i == 0)))
            out_pass++;
          else
            out_fail++;
        end
      end

      if (1) begin : gen_shadow
        logic s = 1'b0;
        always @(s) local_sig_hits++;
      end

      initial begin
        $assertvacuousoff;
        // Module `en` is 1; `outer[1].en` is 1; `outer[0].en` and all `inner.en` are 0.
        outer[0].en = 1'b0;
        outer[1].en = 1'b1;
        outer[0].inner[0].en = 1'b0;
        outer[0].inner[1].en = 1'b0;
        outer[1].inner[0].en = 1'b0;
        outer[1].inner[1].en = 1'b0;

        outer[0].inner[0].req = 1'b1;
        outer[1].inner[0].req = 1'b1;
        outer[1].inner[1].req = 1'b1;
        #1 gen_shadow.s = 1'b1;
        #1 gen_shadow.s = 1'b0;
        #1 gen_shadow.s = 1'b1;
        #2 clk = 1'b1; #5 clk = 1'b0;

        outer[0].inner[0].req = 1'b0;
        outer[1].inner[0].req = 1'b0;
        outer[1].inner[1].req = 1'b0;
        #5 clk = 1'b1; #5 clk = 1'b0;
        #1;
        $display("MOD=%0d/%0d OUT=%0d/%0d SHAD=%0d",
                 mod_pass, mod_fail, out_pass, out_fail, local_sig_hits);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_gen_inner_shadow.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  // `a_mod`: 3 active cells all pass because callee reads top.en == 1 (not inner.en == 0).
  // `a_out`: (outer=1, inner=0) passes; (outer=0, inner=0) fails; (outer=1, inner=1) vacuous.
  // `gen_shadow.s`: toggled 3 times before any clock edge as a plain local signal, not `@(s())`.
  EXPECT_NE(res->stdout_text.find("MOD=3/0 OUT=1/1 SHAD=3"), std::string::npos) << res->stdout_text;
}

TEST(SvppSvaTest, GenerateSvaSiblingGenerateCallSameGenvar) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      logic clk = 1'b0;
      logic [1:0] sig = 2'b00;
      int sib_mod_pass [2];
      int sib_mod_fail [2];
      int sib_loc_pass [2];
      int sib_loc_fail [2];

      for (genvar i = 0; i < 2; i++) begin : g1
        logic [1:0] sig = 2'b00;  // Shadows module-level `sig`!
        logic [1:0] ack = 2'b00;
        property p(logic x);
          @(posedge clk) x |-> (ack[i] && sig[i]);
        endproperty
      end

      for (genvar i = 0; i < 2; i++) begin : g2
        logic local_req = 1'b0;

        a_sib_mod: assert property (g1[0].p(sig[i]))
          sib_mod_pass[i]++;
        else
          sib_mod_fail[i]++;

        a_sib_loc: assert property (g1[1].p(local_req))
          sib_loc_pass[i]++;
        else
          sib_loc_fail[i]++;
      end

      initial begin
        $assertvacuousoff;
        sib_mod_pass[0] = 0; sib_mod_pass[1] = 0;
        sib_mod_fail[0] = 0; sib_mod_fail[1] = 0;
        sib_loc_pass[0] = 0; sib_loc_pass[1] = 0;
        sib_loc_fail[0] = 0; sib_loc_fail[1] = 0;

        // Cycle 1: module sig = 2'b10 (so g2[1] triggers g1[0].p, g2[0] vacuous).
        // g1[0] has ack[0]=1, sig[0]=1 -> g2[1].a_sib_mod PASSES!
        // g2[0].local_req = 1, g2[1].local_req = 0.
        // g1[1] has ack[1]=0, sig[1]=1 -> g2[0].a_sib_loc FAILS!
        sig = 2'b10;
        g1[0].sig = 2'b01;
        g1[0].ack = 2'b01;
        g1[1].sig = 2'b10;
        g1[1].ack = 2'b00;
        g2[0].local_req = 1'b1;
        g2[1].local_req = 1'b0;
        #5 clk = 1'b1; #5 clk = 1'b0;

        // Cycle 2: module sig = 2'b01 (g2[0] triggers g1[0].p), g1[0].ack[0]=0 -> FAILS!
        // g2[1].local_req = 1, g1[1].ack[1]=1, g1[1].sig[1]=1 -> PASSES!
        sig = 2'b01;
        g1[0].ack = 2'b00;
        g1[1].ack = 2'b10;
        g2[0].local_req = 1'b0;
        g2[1].local_req = 1'b1;
        #5 clk = 1'b1; #5 clk = 1'b0;

        sig = 2'b00;
        g2[0].local_req = 1'b0;
        g2[1].local_req = 1'b0;
        #5 clk = 1'b1; #5 clk = 1'b0;
        #1;
        $display("SM=%0d,%0d/%0d,%0d SL=%0d,%0d/%0d,%0d",
                 sib_mod_pass[0], sib_mod_pass[1], sib_mod_fail[0], sib_mod_fail[1],
                 sib_loc_pass[0], sib_loc_pass[1], sib_loc_fail[0], sib_loc_fail[1]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_gen_sibling_call.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_NE(res->stdout_text.find("SM=0,1/1,0 SL=0,1/1,0"), std::string::npos) << res->stdout_text;
}

TEST(SvppSvaTest, GenerateSvaNestedThreeLevelCallWithLocalVarsAndShadowing) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      logic clk = 1'b0;
      int nest_pass = 0;
      int nest_fail = 0;

      for (genvar i = 0; i < 2; i++) begin : g1
        logic en = 1'b0;
        sequence s_leaf(logic a);
          logic cap;
          (a, cap = en) ##1 (cap && (i == 0));
        endsequence
      end

      for (genvar i = 0; i < 2; i++) begin : g2
        logic en = 1'b0;
        property p_mid(logic b);
          @(posedge clk) b |-> g1[0].s_leaf(en && (i == 1));
        endproperty
      end

      for (genvar i = 0; i < 2; i++) begin : g3
        logic en = 1'b0;
        a_nest: assert property (g2[1].p_mid(en && (i == 0)))
          nest_pass++;
        else
          nest_fail++;
      end

      initial begin
        $assertvacuousoff;
        // Cycle 1: g3[0].en=1 triggers g2[1].p_mid; g2[1].en=1 enters g1[0].s_leaf;
        // g1[0].en=1 captured into `cap` (g1[1].en=0, g2[0].en=0, g3[1].en=1 ignored).
        g3[0].en = 1'b1;
        g3[1].en = 1'b1;
        g2[1].en = 1'b1;
        g2[0].en = 1'b0;
        g1[0].en = 1'b1;
        g1[1].en = 1'b0;
        #5 clk = 1'b1; #5 clk = 1'b0;

        // Cycle 2: cap == 1 && g1[0]'s i == 0 -> PASS!
        // Also re-trigger with g1[0].en=0 so Cycle 3 FAILS!
        g1[0].en = 1'b0;
        #5 clk = 1'b1; #5 clk = 1'b0;

        // Cycle 3: cap == 0 -> FAIL!
        g3[0].en = 1'b0;
        #5 clk = 1'b1; #5 clk = 1'b0;
        #1;
        $display("NEST=%0d/%0d", nest_pass, nest_fail);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_gen_nested_3lvl.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_NE(res->stdout_text.find("NEST=1/1"), std::string::npos) << res->stdout_text;
}

TEST(SvppSvaTest, GenerateSequenceEventsShadowedGenvarAndParameterizedMember) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      logic clk = 1'b0;
      logic [1:0] stim = 2'b00;
      logic [1:0] stim_t = 2'b00;
      int outer_hits [2];
      int param_hits [2];
      int trig_hits [2];

      for (genvar i = 0; i < 2; i++) begin : outer
        for (genvar i = 0; i < 2; i++) begin : inner
          logic trig = 1'b0;
          sequence s;
            @(posedge clk) trig && (i == 1);
          endsequence
        end
        // `outer[0]` waits on `outer[0].inner[1].s` (where inner `i == 1` -> triggers!).
        // `outer[1]` waits on `outer[1].inner[0].s` (where inner `i == 0` -> never triggers!).
        always @(inner[1 - i].s) outer_hits[i]++;
      end

      for (genvar i = 0; i < 2; i++) begin : g
        logic gate = 1'b0;
        sequence seq(logic a);
          @(posedge clk) a && gate && (i == 0);
        endsequence
      end

      for (genvar i = 0; i < 2; i++) begin : g_wait
        always @(g[0].seq(stim[i])) param_hits[i]++;
        always @(g[0].seq(stim_t[i]).triggered) trig_hits[i]++;
      end

      initial begin
        outer_hits[0] = 0; outer_hits[1] = 0;
        param_hits[0] = 0; param_hits[1] = 0;
        trig_hits[0]  = 0; trig_hits[1]  = 0;

        // Cycle 1: fire outer[0].inner[1].trig and outer[1].inner[0].trig;
        // fire g[0].gate=1, stim=2'b10 (only g_wait[1] matches), stim_t=2'b01 (only g_wait[0]).
        outer[0].inner[1].trig = 1'b1;
        outer[1].inner[0].trig = 1'b1;
        g[0].gate = 1'b1;
        stim = 2'b10;
        stim_t = 2'b01;
        #5 clk = 1'b1; #5 clk = 1'b0;

        // Cycle 2: fire stim=2'b11 (both g_wait[0] and g_wait[1]), stim_t=2'b10 (g_wait[1]).
        outer[0].inner[1].trig = 1'b0;
        outer[1].inner[0].trig = 1'b0;
        stim = 2'b11;
        stim_t = 2'b10;
        #5 clk = 1'b1; #5 clk = 1'b0;

        #1;
        $display("OH=%0d,%0d PH=%0d,%0d TH=%0d,%0d",
                 outer_hits[0], outer_hits[1],
                 param_hits[0], param_hits[1],
                 trig_hits[0], trig_hits[1]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_gen_seq_events.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_NE(res->stdout_text.find("OH=1,0 PH=1,2 TH=1,1"), std::string::npos) << res->stdout_text;
}

TEST(SvppSvaTest, GenerateSvaInferredClkDisableAndDottedShadowRooting) {
  constexpr std::string_view kSv = R"sv(
    `timescale 1ns/1ps
    module top;
      logic clk = 1'b0;
      logic rst = 1'b0;
      logic ok = 1'b1;
      int inner_clk_pass = 0;
      int inner_clk_fail = 0;
      int twohop_pass = 0;
      int twohop_fail = 0;
      int dotted_pass = 0;
      int dotted_fail = 0;

      // (a1) Module-level property with inner kClocked node referencing top.clk.
      property p_inner_clk(logic x);
        (@(posedge clk) (x |-> ok));
      endproperty

      // (a2) Module-level property with inferred clk + disable iff referencing top.clk/top.rst.
      property p_mod_dis(logic x);
        @(posedge clk) disable iff (rst) x |-> ok;
      endproperty

      // Middle generate block (does NOT shadow clk or rst) forwarding to p_mod_dis.
      if (1) begin : g_mid
        property p_mid(logic x);
          p_mod_dis(x);
        endproperty
      end

      // Caller generate block that shadows BOTH clk (stuck 0) and rst (stuck 1)!
      if (1) begin : g_call
        logic clk = 1'b0;
        logic rst = 1'b1;
        logic req = 1'b0;

        a_inner_clk: assert property (p_inner_clk(req))
          inner_clk_pass++;
        else
          inner_clk_fail++;

        a_twohop: assert property (g_mid.p_mid(req))
          twohop_pass++;
        else
          twohop_fail++;
      end

      // (b) Dotted generate-prefixed key `g[0].a` passed into `outer.g[0].p_chk(a)` where
      //     `outer.g[0].a` also exists (must read `g[0].a == 1`, NOT `outer.g[0].a == 0`).
      if (1) begin : outer
        for (genvar k = 0; k < 1; k++) begin : g
          logic a = 1'b0;  // Shadowing local `a` inside `outer.g[0]`!
          property p_chk(logic x);
            @(posedge clk) x |-> ok;
          endproperty
        end
      end

      for (genvar k = 0; k < 1; k++) begin : g
        logic a = 1'b0;
        a_dotted: assert property (outer.g[0].p_chk(a))
          dotted_pass++;
        else
          dotted_fail++;
      end

      initial begin
        $assertvacuousoff;
        // Cycle 1: drive g_call.req=1, g[0].a=1 while g_call.clk stays 0, g_call.rst stays 1,
        // and outer.g[0].a stays 0. Top clk pulses once with top.rst=0, top.ok=1.
        g_call.req = 1'b1;
        g[0].a = 1'b1;
        outer.g[0].a = 1'b0;
        #5 clk = 1'b1; #5 clk = 1'b0;

        g_call.req = 1'b0;
        g[0].a = 1'b0;
        #5 clk = 1'b1; #5 clk = 1'b0;
        #1;
        $display("IC=%0d/%0d TH=%0d/%0d DT=%0d/%0d",
                 inner_clk_pass, inner_clk_fail,
                 twohop_pass, twohop_fail,
                 dotted_pass, dotted_fail);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_gen_root_shadow.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_NE(res->stdout_text.find("IC=1/0 TH=1/0 DT=1/0"), std::string::npos) << res->stdout_text;
}

}  // namespace
