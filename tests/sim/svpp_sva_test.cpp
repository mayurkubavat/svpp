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

}  // namespace
