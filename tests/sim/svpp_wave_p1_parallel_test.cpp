/// @file svpp_wave_p1_parallel_test.cpp
/// @brief End-to-end verification of Wave P1 scalar and `--backend parallel`
///        throughput multipliers:
///        1. `unique` / `unique0` / `priority` qualifier parity in `EvalPureStmt`
///           across `always_comb` and `always_ff` (scalar vs 4-thread parallel).
///        2. Coalesced multi-clock `ff_wave` + interleaved non-pure processes +
///           pure helper `FuncCallIrExpr` (with `for`/`break`/`continue`/`return`
///           and nested pure helper calls) verified bit-identical across scalar
///           and 4-thread parallel runs.
///        3. Static `wait(cond)` sensitivity subscription (signal wake, array
///           element wake, fallback for `shared_local_cells` and function calls,
///           and checkpoint save/restore + snapshot restore while blocked).
///        4. `pending_cycle_drives` per-clock bucketing (direct IR test) and
///           O(1) VIF / hierarchical sub-interface lookup parity.

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "svpp/base/logic4.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/sim/checkpoint.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Logic4;
using svpp::ProcessId;
using svpp::ScopeId;
using svpp::SignalId;
using svpp::SourceLoc;
using svpp::frontend::CompileString;
using svpp::ir::AssignIrStmt;
using svpp::ir::BlockIrStmt;
using svpp::ir::ConstExpr;
using svpp::ir::DelayIrStmt;
using svpp::ir::IrEdge;
using svpp::ir::IrExpr;
using svpp::ir::IrExprPtr;
using svpp::ir::IrLvalue;
using svpp::ir::IrStmt;
using svpp::ir::IrStmtPtr;
using svpp::ir::PartitionPlan;
using svpp::ir::SignalLval;
using svpp::ir::SimClockingBlock;
using svpp::ir::SimDesign;
using svpp::ir::SimProcess;
using svpp::ir::SimProcessKind;
using svpp::ir::SimScope;
using svpp::ir::SimSignal;
using svpp::sim::BackendKind;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;
using svpp::sim::RunResult;

struct ScopedTempDir {
  std::filesystem::path dir;
  explicit ScopedTempDir(std::string_view tag) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = std::filesystem::temp_directory_path() / fmt::format("svpp_p1_{}_{}", tag, stamp);
    std::filesystem::create_directories(dir);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

struct RunOutput {
  RunResult result;
  std::vector<Logic4> final_signals;
};

RunOutput RunWithBackend(const SimDesign& design, BackendKind backend, uint32_t threads) {
  RunOptions opts;
  opts.backend = backend;
  opts.threads = threads;
  Kernel kernel(design, opts);
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  RunOutput out;
  if (res.has_value()) {
    out.result = std::move(*res);
  }
  out.final_signals.reserve(design.signals.size());
  for (size_t i = 0; i < design.signals.size(); ++i) {
    out.final_signals.push_back(
        kernel.State().ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
  }
  return out;
}

// =============================================================================
// 1. `unique` / `unique0` / `priority` Qualifier Parity (Scalar vs 4-Thread)
// =============================================================================

TEST(SvppWaveP1ParallelTest, QualifierParityCombAndFfScalarVsParallel) {
  // Build enough parallel comb/ff lanes so total cost comfortably exceeds the
  // 1024-op adaptive cutoff and exercises real 4-thread ParallelWavePool dispatch.
  std::string sv = R"(
module qual_lane #(parameter int ID = 0) (
  input  logic       clk,
  input  bit   [3:0] sel,
  output logic [7:0] comb_y,
  output logic [7:0] ff_y
);
  bit [7:0] fast_if_y;
  always_comb begin
    unique if (sel[0]) begin
      fast_if_y = 8'h11 + ID[7:0];
    end else if (sel[1]) begin
      fast_if_y = 8'h22 + ID[7:0];
    end

    unique0 case (sel[2:0])
      3'd0:    comb_y = fast_if_y ^ 8'h01;
      3'd1:    comb_y = fast_if_y ^ 8'h02;
      3'd1:    comb_y = fast_if_y ^ 8'h03;
      3'd2:    comb_y = fast_if_y ^ 8'h04;
    endcase
  end

  always_ff @(posedge clk) begin
    priority case (sel[2:0])
      3'd0:    ff_y <= comb_y + 8'd1;
      3'd1:    ff_y <= comb_y + 8'd2;
      3'd2:    ff_y <= comb_y + 8'd3;
    endcase
  end
endmodule

module top;
  logic clk = 0;
  bit [3:0] sel = 4'b0000;
  always #5 clk = ~clk;
)";
  constexpr int kLanes = 40;
  for (int i = 0; i < kLanes; ++i) {
    sv += fmt::format(
        "  logic [7:0] cy_{0}, fy_{0};\n"
        "  qual_lane #(.ID({0})) u_{0} (.clk(clk), .sel(sel), .comb_y(cy_{0}), .ff_y(fy_{0}));\n",
        i);
  }
  sv += R"(
  initial begin
    #2  sel = 4'b0011; // unique if overlap (2 conditions true) + priority case no-match (3)
    #10 sel = 4'b0000; // unique if no-match + valid unique0/priority case match (0)
    #10 sel = 4'b0001; // valid unique if + unique0 case overlap (1 matches twice)
    #10 sel = 4'b0100; // unique if no-match + unique0 valid no-match + priority case no-match
    #10;
    $display("DONE cy0=%0h fy0=%0h cy39=%0h fy39=%0h", cy_0, fy_0, cy_39, fy_39);
    $finish;
  end
endmodule
)";

  auto design = CompileString("qual_parity.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  int comb_eligible = 0;
  int ff_eligible = 0;
  int qualified_2state_fast = 0;
  for (size_t i = 0; i < design->processes.size(); ++i) {
    if (plan.parallel_comb_eligible[i]) {
      ++comb_eligible;
      if (plan.two_state_cone_eligible[i]) {
        ++qualified_2state_fast;
      }
    }
    if (plan.parallel_ff_eligible[i]) {
      ++ff_eligible;
    }
  }
  EXPECT_EQ(comb_eligible, kLanes);
  EXPECT_EQ(ff_eligible, kLanes);
  EXPECT_EQ(qualified_2state_fast, 0) << "Qualified `if` must not bypass qualifier checks";

  const RunOutput scalar = RunWithBackend(*design, BackendKind::kCpuScalar, 1u);
  const RunOutput parallel = RunWithBackend(*design, BackendKind::kCpuParallel, 4u);

  EXPECT_EQ(scalar.result.stdout_text, parallel.result.stdout_text);
  EXPECT_NE(scalar.result.stdout_text.find("Warning: unique if overlap violation"),
            std::string::npos);
  EXPECT_NE(scalar.result.stdout_text.find("Warning: unique if no-match violation"),
            std::string::npos);
  EXPECT_NE(scalar.result.stdout_text.find("Warning: unique0 case overlap violation"),
            std::string::npos);
  EXPECT_NE(scalar.result.stdout_text.find("Warning: priority case no-match violation"),
            std::string::npos);
  EXPECT_EQ(scalar.result.stdout_text.find("Warning: unique0 case no-match violation"),
            std::string::npos);
  ASSERT_EQ(scalar.final_signals.size(), parallel.final_signals.size());
  for (size_t i = 0; i < scalar.final_signals.size(); ++i) {
    EXPECT_EQ(scalar.final_signals[i], parallel.final_signals[i])
        << "signal mismatch at " << design->signals[i].full_path;
  }
}

// =============================================================================
// 2. Coalesced Multi-Clock `ff_wave` + Pure Helper `FuncCallIrExpr`
// =============================================================================

TEST(SvppWaveP1ParallelTest, CoalescedMultiClockFfWaveAndPureHelperFunctions) {
  std::string sv = R"(
module top;
  logic clk_a = 0;
  logic clk_b = 0;
  logic [31:0] seed = 32'h1357_9BDF;
  logic [31:0] impure_sink = 32'd0;

  // Toggle both clocks simultaneously every 10 ticks to coalesce multi-clock FFs.
  always #5 begin
    clk_a = ~clk_a;
    clk_b = ~clk_b;
  end

  function automatic logic [31:0] rot_xor(input logic [31:0] v, input logic [31:0] k);
    return {v[23:0], v[31:24]} ^ k;
  endfunction

  function automatic logic [31:0] mix_step(input logic [31:0] x, input logic [7:0] lane);
    logic [31:0] acc;
    int i;
    acc = x ^ {24'd0, lane};
    for (i = 0; i < 8; i = i + 1) begin
      if (i == 2) continue;
      acc = rot_xor(acc + 32'h0101_0001 + i[31:0], seed);
      if (i == 6 && acc[0]) break;
    end
    if (lane == 8'd0) begin
      return acc ^ 32'hAAAA_5555;
    end
    return acc;
  endfunction

  // Impure helper (mutates module signal) must be rejected by BuildPureSubprogramMask.
  function automatic logic [31:0] impure_helper(input logic [31:0] x);
    impure_sink = x;
    return x + 32'd1;
  endfunction

  // Recursive helper must be conservatively rejected by 3-state DFS.
  function automatic int rec_sum(input int n);
    if (n <= 0) return 0;
    return n + rec_sum(n - 1);
  endfunction
)";

  constexpr int kLanes = 48;
  for (int i = 0; i < kLanes; ++i) {
    const char* clk_name = (i % 2 == 0) ? "clk_a" : "clk_b";
    sv += fmt::format(
        "  logic [31:0] comb_{0}, reg_{0};\n"
        "  always_comb begin\n"
        "    comb_{0} = mix_step(reg_{0} ^ 32'd{0}, 8'd{0});\n"
        "  end\n"
        "  always_ff @(posedge {1}) begin\n"
        "    reg_{0} <= mix_step(comb_{0}, 8'd{0});\n"
        "  end\n",
        i, clk_name);
    if (i == 12 || i == 28) {
      // Interleave non-pure processes on the same clock edges.
      sv += fmt::format(
          "  logic [31:0] side_{0} = 32'd0;\n"
          "  always @(posedge {1}) begin\n"
          "    side_{0} <= impure_helper(reg_{0}) + rec_sum(3);\n"
          "  end\n",
          i, clk_name);
    }
  }
  sv += R"(
  initial begin
    for (int i = 0; i < 6; i = i + 1) begin
      @(posedge clk_a);
      #1 seed = seed + 32'h0011_2233;
    end
    #5;
    $display("FINAL r0=%08h r1=%08h r23=%08h r47=%08h s12=%08h s28=%08h",
             reg_0, reg_1, reg_23, reg_47, side_12, side_28);
    $finish;
  end
endmodule
)";

  auto design = CompileString("coalesced_ff_pure_fn.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  ASSERT_EQ(plan.pure_subprogram_eligible.size(), design->subprograms.size());

  bool saw_rot_xor = false;
  bool saw_mix_step = false;
  bool saw_impure = false;
  bool saw_rec = false;
  for (size_t i = 0; i < design->subprograms.size(); ++i) {
    const std::string& p = design->subprograms[i].full_path;
    if (p.find("rot_xor") != std::string::npos) {
      saw_rot_xor = true;
      EXPECT_TRUE(plan.pure_subprogram_eligible[i]) << p;
    } else if (p.find("mix_step") != std::string::npos) {
      saw_mix_step = true;
      EXPECT_TRUE(plan.pure_subprogram_eligible[i]) << p;
    } else if (p.find("impure_helper") != std::string::npos) {
      saw_impure = true;
      EXPECT_FALSE(plan.pure_subprogram_eligible[i]) << p;
    } else if (p.find("rec_sum") != std::string::npos) {
      saw_rec = true;
      EXPECT_FALSE(plan.pure_subprogram_eligible[i]) << p;
    }
  }
  EXPECT_TRUE(saw_rot_xor);
  EXPECT_TRUE(saw_mix_step);
  EXPECT_TRUE(saw_impure);
  EXPECT_TRUE(saw_rec);

  int comb_elig = 0;
  int ff_elig = 0;
  for (size_t i = 0; i < design->processes.size(); ++i) {
    if (plan.parallel_comb_eligible[i]) {
      ++comb_elig;
    }
    if (plan.parallel_ff_eligible[i]) {
      ++ff_elig;
    }
  }
  EXPECT_EQ(comb_elig, kLanes);
  EXPECT_EQ(ff_elig, kLanes);

  const RunOutput scalar = RunWithBackend(*design, BackendKind::kCpuScalar, 1u);
  const RunOutput parallel = RunWithBackend(*design, BackendKind::kCpuParallel, 4u);

  EXPECT_EQ(scalar.result.stdout_text, parallel.result.stdout_text);
  EXPECT_NE(scalar.result.stdout_text.find("FINAL "), std::string::npos);
  ASSERT_EQ(scalar.final_signals.size(), parallel.final_signals.size());
  for (size_t i = 0; i < scalar.final_signals.size(); ++i) {
    EXPECT_EQ(scalar.final_signals[i], parallel.final_signals[i])
        << "signal mismatch at " << design->signals[i].full_path;
  }
}

// =============================================================================
// 3. Static `wait(cond)` Sensitivity Subscription, Fallback & Checkpoint
// =============================================================================

TEST(SvppWaveP1ParallelTest, StaticWaitCondSubscriptionFallbackAndCheckpoint) {
  ScopedTempDir tmp("wait_cond");
  const std::string sv = R"(
module top;
  logic [7:0]  sig_a = 8'h00;
  logic [7:0]  sig_b = 8'h00;
  logic [7:0]  noise = 8'h00;
  logic [15:0] mem [0:7];
  logic [2:0]  idx = 3'd3;
  logic        fn_gate = 1'b0;
  logic        woke_sig = 1'b0;
  logic        woke_arr = 1'b0;
  logic        woke_fn  = 1'b0;
  logic        woke_sh  = 1'b0;

  function automatic logic check_gate();
    return fn_gate;
  endfunction

  // Unrelated high-rate toggle that must not break static subscriptions.
  always #2 noise = noise + 8'd1;

  // Subscribed signal waiter.
  initial begin
    wait (sig_a == 8'h5A && sig_b[3:0] == 4'hC);
    woke_sig = 1'b1;
    $display("WOKE_SIG t=%0t", $time);
  end

  // Subscribed array element waiter.
  initial begin
    wait (mem[idx] == 16'hBEEF);
    woke_arr = 1'b1;
    $display("WOKE_ARR t=%0t", $time);
  end

  // Fallback always-poll waiter (function call).
  initial begin
    wait (check_gate());
    woke_fn = 1'b1;
    $display("WOKE_FN t=%0t", $time);
  end

  // Fallback always-poll waiter (forked shared local cell).
  initial begin
    automatic int shared_flag = 0;
    fork
      begin
        wait (shared_flag == 1);
        woke_sh = 1'b1;
        $display("WOKE_SHARED t=%0t", $time);
      end
      begin
        #35 shared_flag = 1;
      end
    join
  end

  // Stimulus sequence spanning checkpoint at t=20.
  initial begin
    mem[3] = 16'h0000;
    #10 sig_a = 8'h5A;
    #20 sig_b = 8'h3C;      // t=30: wakes sig waiter
    #10 mem[3] = 16'hBEEF;  // t=40: wakes arr waiter
    #10 fn_gate = 1'b1;     // t=50: wakes fn waiter
    #10;
    $display("ALL %0d %0d %0d %0d", woke_sig, woke_arr, woke_fn, woke_sh);
    $finish;
  end
endmodule
)";

  auto design = CompileString("wait_cond_sub.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Reference uninterrupted run.
  std::string ref_stdout;
  {
    Kernel ref(*design);
    auto r = ref.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    ref_stdout = r->stdout_text;
    EXPECT_NE(ref_stdout.find("WOKE_SIG t=30"), std::string::npos);
    EXPECT_NE(ref_stdout.find("WOKE_SHARED t=35"), std::string::npos);
    EXPECT_NE(ref_stdout.find("WOKE_ARR t=40"), std::string::npos);
    EXPECT_NE(ref_stdout.find("WOKE_FN t=50"), std::string::npos);
    EXPECT_NE(ref_stdout.find("ALL 1 1 1 1"), std::string::npos);
  }

  // Save checkpoint at t=20 (all 4 wait(cond) processes are currently blocked!)
  // and restore into a brand-new Kernel, verifying subscriptions are rebuilt cleanly.
  const auto ckpt_path = tmp.dir / "wait_cond.ckpt";
  {
    Kernel k1(*design);
    ASSERT_TRUE(k1.RunUntil(20).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());
  }
  {
    Kernel k2(*design);
    ASSERT_TRUE(k2.LoadCheckpoint(ckpt_path).has_value());
    auto r2 = k2.Run();
    ASSERT_TRUE(r2.has_value()) << r2.error().Format();
    EXPECT_EQ(r2->stdout_text, ref_stdout);
  }

  // Also test in-memory CaptureSnapshot / RestoreSnapshot while blocked on wait(cond)
  // (state-only snapshot before any waiter wakes at t=30).
  {
    Kernel k3(*design);
    ASSERT_TRUE(k3.RunUntil(20).has_value());
    const auto snap = k3.CaptureSnapshot();
    ASSERT_TRUE(k3.RunUntil(25).has_value());
    k3.RestoreSnapshot(snap);
    auto r3 = k3.Run();
    ASSERT_TRUE(r3.has_value()) << r3.error().Format();
    EXPECT_NE(r3->stdout_text.find("WOKE_SIG t=30"), std::string::npos);
    EXPECT_NE(r3->stdout_text.find("WOKE_SHARED t=35"), std::string::npos);
    EXPECT_NE(r3->stdout_text.find("WOKE_ARR t=40"), std::string::npos);
    EXPECT_NE(r3->stdout_text.find("WOKE_FN t=50"), std::string::npos);
    EXPECT_NE(r3->stdout_text.find("ALL 1 1 1 1"), std::string::npos);
  }
}

// =============================================================================
// 4a. `pending_cycle_drives` Per-Clock Bucketing (Direct IR Test, Zero SV Clocking)
// =============================================================================

TEST(SvppWaveP1ParallelTest, PendingCycleDrivesPerClockBucketing) {
  SimDesign design;
  SimScope top_scope;
  top_scope.id = ScopeId(0u);
  top_scope.name = "top";
  top_scope.full_path = "top";

  auto add_sig = [&](std::string name, uint32_t width) -> SignalId {
    const SignalId id(static_cast<uint32_t>(design.signals.size()));
    SimSignal s;
    s.id = id;
    s.scope = ScopeId(0u);
    s.name = name;
    s.full_path = "top." + name;
    s.width = width;
    s.four_state = true;
    s.init_val = Logic4::Zero(width, false);
    design.signals.push_back(std::move(s));
    top_scope.signals.push_back(id);
    return id;
  };

  const SignalId clk0 = add_sig("clk0", 1u);
  const SignalId clk1 = add_sig("clk1", 1u);
  const SignalId dst0 = add_sig("dst0", 8u);
  const SignalId dst1 = add_sig("dst1", 8u);
  std::vector<SignalId> noise_sigs;
  for (int i = 0; i < 6; ++i) {
    noise_sigs.push_back(add_sig(fmt::format("noise_{}", i), 8u));
  }
  design.scopes.push_back(std::move(top_scope));

  // Register two clocking descriptors in IR (no SV clocking syntax needed).
  SimClockingBlock cb0;
  cb0.name = "cb0";
  cb0.owner_scope = ScopeId(0u);
  cb0.clock_sig = clk0;
  cb0.clock_edge = IrEdge::kPosedge;
  cb0.signals.emplace("dst0", dst0);
  design.clockings.push_back(std::move(cb0));

  SimClockingBlock cb1;
  cb1.name = "cb1";
  cb1.owner_scope = ScopeId(0u);
  cb1.clock_sig = clk1;
  cb1.clock_edge = IrEdge::kPosedge;
  cb1.signals.emplace("dst1", dst1);
  design.clockings.push_back(std::move(cb1));

  auto make_const = [](uint32_t w, uint64_t val) -> IrExprPtr {
    return std::make_unique<IrExpr>(IrExpr{
        .node = ConstExpr{.value = Logic4::FromU64(w, val, false)},
        .loc = SourceLoc::Unknown(),
    });
  };
  auto make_cycle_drive = [&](SignalId target, uint32_t cb_id, SignalId clk, uint64_t cycles,
                              uint64_t val) -> IrStmtPtr {
    AssignIrStmt asgn;
    asgn.lhs.width = 8u;
    asgn.lhs.four_state = true;
    asgn.lhs.target = SignalLval{.signal = target,
                                 .clocking = std::make_unique<svpp::ir::ClockingDriveMeta>(
                                     svpp::ir::ClockingDriveMeta{.block_id = cb_id})};
    asgn.rhs = make_const(8u, val);
    asgn.non_blocking = true;
    asgn.intra = std::make_unique<svpp::ir::AssignIntraDelay>(svpp::ir::AssignIntraDelay{
        .cycle_delay = make_const(32u, cycles),
        .cycle_clk = clk,
        .cycle_edge = IrEdge::kPosedge,
    });
    return std::make_unique<IrStmt>(IrStmt{.node = std::move(asgn), .loc = SourceLoc::Unknown()});
  };
  auto make_sig_write = [&](SignalId sig, uint32_t w, uint64_t val) -> IrStmtPtr {
    AssignIrStmt asgn;
    asgn.lhs.width = w;
    asgn.lhs.four_state = true;
    asgn.lhs.target = SignalLval{.signal = sig};
    asgn.rhs = make_const(w, val);
    asgn.non_blocking = false;
    return std::make_unique<IrStmt>(IrStmt{.node = std::move(asgn), .loc = SourceLoc::Unknown()});
  };
  auto make_delay = [&](uint64_t dt, IrStmtPtr body) -> IrStmtPtr {
    return std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = make_const(64u, dt), .body = std::move(body)},
        .loc = SourceLoc::Unknown(),
    });
  };

  // Queue out-of-order countdowns on clk0 (##2 -> 0x22, ##1 -> 0x11) and clk1 (##3 -> 0x33),
  // toggle non-clock signals heavily, and step clk0/clk1 independently.
  BlockIrStmt seq;
  seq.stmts.push_back(make_cycle_drive(dst0, 0u, clk0, 2u, 0x22u));
  seq.stmts.push_back(make_cycle_drive(dst0, 0u, clk0, 1u, 0x11u));
  seq.stmts.push_back(make_cycle_drive(dst1, 1u, clk1, 3u, 0x33u));
  // Toggle unrelated noise signals at t=5 (must not affect pending drives).
  for (size_t i = 0; i < noise_sigs.size(); ++i) {
    seq.stmts.push_back(make_delay(i == 0u ? 5u : 0u, make_sig_write(noise_sigs[i], 8u, i + 1u)));
  }
  // clk0 posedge #1 at t=10 -> dst0 becomes 0x11.
  seq.stmts.push_back(make_delay(5u, make_sig_write(clk0, 1u, 1u)));
  seq.stmts.push_back(make_delay(5u, make_sig_write(clk0, 1u, 0u)));
  // clk1 posedge #1 at t=20 (remaining=2).
  seq.stmts.push_back(make_delay(5u, make_sig_write(clk1, 1u, 1u)));
  seq.stmts.push_back(make_delay(5u, make_sig_write(clk1, 1u, 0u)));
  // clk0 posedge #2 at t=30 -> dst0 becomes 0x22 (clk0 bucket now empty).
  seq.stmts.push_back(make_delay(5u, make_sig_write(clk0, 1u, 1u)));
  seq.stmts.push_back(make_delay(5u, make_sig_write(clk0, 1u, 0u)));
  // clk1 posedge #2 at t=40 (remaining=1), posedge #3 at t=50 -> dst1 becomes 0x33.
  seq.stmts.push_back(make_delay(5u, make_sig_write(clk1, 1u, 1u)));
  seq.stmts.push_back(make_delay(5u, make_sig_write(clk1, 1u, 0u)));
  seq.stmts.push_back(make_delay(5u, make_sig_write(clk1, 1u, 1u)));
  seq.stmts.push_back(make_delay(5u, make_sig_write(clk1, 1u, 0u)));

  SimProcess proc;
  proc.id = ProcessId(0u);
  proc.scope = ScopeId(0u);
  proc.kind = SimProcessKind::kInitial;
  proc.body = std::make_unique<IrStmt>(IrStmt{.node = std::move(seq), .loc = SourceLoc::Unknown()});
  design.processes.push_back(std::move(proc));

  Kernel k(design);
  ASSERT_TRUE(k.RunUntil(8).has_value());
  EXPECT_EQ(k.State().ReadEffective(dst0).value().ToU64().value_or(0xFF), 0x00u);
  EXPECT_EQ(k.State().ReadEffective(dst1).value().ToU64().value_or(0xFF), 0x00u);

  ASSERT_TRUE(k.RunUntil(15).has_value());
  EXPECT_EQ(k.State().ReadEffective(dst0).value().ToU64().value_or(0xFF), 0x11u);
  EXPECT_EQ(k.State().ReadEffective(dst1).value().ToU64().value_or(0xFF), 0x00u);

  ASSERT_TRUE(k.RunUntil(35).has_value());
  EXPECT_EQ(k.State().ReadEffective(dst0).value().ToU64().value_or(0xFF), 0x22u);
  EXPECT_EQ(k.State().ReadEffective(dst1).value().ToU64().value_or(0xFF), 0x00u);

  ASSERT_TRUE(k.RunUntil(60).has_value());
  EXPECT_EQ(k.State().ReadEffective(dst0).value().ToU64().value_or(0xFF), 0x22u);
  EXPECT_EQ(k.State().ReadEffective(dst1).value().ToU64().value_or(0xFF), 0x33u);
}

// =============================================================================
// 4b. VIF & Hierarchical Sub-Interface O(1) Lookup Parity
// =============================================================================

TEST(SvppWaveP1ParallelTest, VifAndSubInterfaceLookupParity) {
  const std::string sv = R"(
interface leaf_if(input logic clk);
  logic [15:0] data;
  logic [7:0]  tag;
  logic        valid;
endinterface

interface cluster_if(input logic clk);
  leaf_if ch0(clk);
  leaf_if ch1(clk);
  logic [7:0] status;
endinterface

class vif_driver;
  virtual cluster_if vif;
  function new(virtual cluster_if v);
    this.vif = v;
  endfunction

  task drive_and_check();
    @(posedge vif.ch0.clk);
    vif.ch0.data  <= 16'hA1B2;
    vif.ch0.tag   <= 8'h42;
    vif.ch0.valid <= 1'b1;
    vif.ch1.data  <= 16'hC3D4;
    vif.ch1.tag   <= 8'h7E;
    vif.status     = 8'h99;
    @(posedge vif.ch0.clk);
    if (vif.ch0.tag inside {8'h40, 8'h42, 8'h44}) begin
      $display("VIF_OK d0=%04h t0=%02h d1=%04h st=%02h",
               vif.ch0.data, vif.ch0.tag, vif.ch1.data, vif.status);
    end
  endtask
endclass

module top;
  logic clk = 0;
  always #5 clk = ~clk;

  cluster_if bus(clk);
  leaf_if arr[0:1](clk);

  initial begin
    vif_driver drv;
    drv = new(bus);
    drv.drive_and_check();
    arr[0].data = 16'h1122;
    arr[1].data = 16'h3344;
    for (int i = 0; i < 2; i = i + 1) begin
      $display("ARR[%0d]=%04h", i, arr[i].data);
    end
    $finish;
  end
endmodule
)";

  auto design = CompileString("vif_subif_lookup.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const RunOutput scalar = RunWithBackend(*design, BackendKind::kCpuScalar, 1u);
  const RunOutput parallel = RunWithBackend(*design, BackendKind::kCpuParallel, 4u);

  EXPECT_EQ(scalar.result.stdout_text, parallel.result.stdout_text);
  EXPECT_NE(scalar.result.stdout_text.find("VIF_OK d0=a1b2 t0=42 d1=c3d4 st=99"),
            std::string::npos);
  EXPECT_NE(scalar.result.stdout_text.find("ARR[0]=1122"), std::string::npos);
  EXPECT_NE(scalar.result.stdout_text.find("ARR[1]=3344"), std::string::npos);
}

// =============================================================================
// 5. Stale `wait(cond)` Subscription Pruning via `wait_gen` (Zero Double-Poll)
// =============================================================================

TEST(SvppWaveP1ParallelTest, WaitCondStaleSubscriptionDoesNotDoublePoll) {
  const std::string sv = R"(
module top;
  logic a = 1'b0;
  logic done = 1'b0;

  function automatic logic poll_with_side_effect();
    $display("POLL t=%0t", $time);
    return done;
  endfunction

  // First blocks on a statically subscribed signal (`wait(a == 1)`), then
  // transitions to an always-poll function wait while `a` continues toggling.
  initial begin
    wait (a == 1'b1);
    wait (poll_with_side_effect());
    $display("DONE t=%0t", $time);
  end

  initial begin
    #5  a = 1'b1;    // wakes first wait; enters second wait at t=5
    #10 a = 1'b0;    // t=15: toggles `a` -> must poll ONLY ONCE, not twice!
    #10 a = 1'b1;    // t=25: toggles `a` -> must poll ONLY ONCE, not twice!
    #10 done = 1'b1; // t=35: wakes second wait
    #5  $finish;
  end
endmodule
)";

  auto design = CompileString("wait_cond_stale_sub.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  auto count_substr = [](const std::string& hay, std::string_view needle) {
    size_t count = 0;
    size_t pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string::npos) {
      ++count;
      pos += needle.size();
    }
    return count;
  };
  EXPECT_EQ(count_substr(res->stdout_text, "POLL t=15\n"), 1u) << res->stdout_text;
  EXPECT_EQ(count_substr(res->stdout_text, "POLL t=25\n"), 1u) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("DONE t=35\n"), std::string::npos) << res->stdout_text;
}

// =============================================================================
// 6. Edge-Split Fanout + `sva_by_clock` + `signal_hook_flags_` Dynamic Wakeups
// =============================================================================

TEST(SvppWaveP1ParallelTest, EdgeSplitFanoutSvaClockAndDynamicHookFlags) {
  ScopedTempDir tmp("edge_split_hooks");
  const std::string sv = R"(
module top;
  logic clk = 1'b0;
  logic [7:0] pos_cnt = 8'd0;
  logic [7:0] neg_cnt = 8'd0;
  logic [7:0] edge_cnt = 8'd0;
  logic [7:0] src = 8'h10;
  logic [7:0] assign_dst = 8'h00;
  logic [7:0] force_dst = 8'h00;
  logic       dyn_sig = 1'b0;
  logic       dyn_woke = 1'b0;
  logic       sva_ok = 1'b1;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    pos_cnt <= pos_cnt + 8'd1;
  end

  always_ff @(negedge clk) begin
    neg_cnt <= neg_cnt + 8'd1;
  end

  always @(edge clk) begin
    edge_cnt <= edge_cnt + 8'd1;
  end

  // Edge-split concurrent SVAs on posedge vs negedge of the same clock.
  assert property (@(posedge clk) sva_ok);
  assert property (@(negedge clk) sva_ok);

  // Dynamic waiter on a signal that has zero static fanout at t=0.
  initial begin
    @(posedge dyn_sig);
    dyn_woke = 1'b1;
    $display("DYN_WOKE t=%0t", $time);
  end

  // Procedural continuous `assign` and dynamic `force` on quiet dependency signal `src`.
  initial begin
    #3;
    assign assign_dst = src + 8'h01;
    force force_dst = src ^ 8'hFF;
    #4 src = 8'h22;       // t=7: must re-evaluate both assign_dst (0x23) and force_dst (0xDD)
    #1 $display("T8 assign=%02h force=%02h", assign_dst, force_dst);
    #4 dyn_sig = 1'b1;    // t=12: wakes dynamic waiter
    #8 src = 8'h35;       // t=20: re-evaluates assign_dst (0x36) and force_dst (0xCA)
    #1 $display("T21 assign=%02h force=%02h", assign_dst, force_dst);
    deassign assign_dst;
    release force_dst;
    #10;
    $display("FINAL pos=%0d neg=%0d edge=%0d dyn=%0d", pos_cnt, neg_cnt, edge_cnt, dyn_woke);
    $finish;
  end
endmodule
)";

  auto design = CompileString("edge_split_hooks.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  std::string ref_stdout;
  {
    Kernel k(*design);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    ref_stdout = r->stdout_text;
    EXPECT_NE(ref_stdout.find("T8 assign=23 force=dd"), std::string::npos) << ref_stdout;
    EXPECT_NE(ref_stdout.find("DYN_WOKE t=12"), std::string::npos) << ref_stdout;
    EXPECT_NE(ref_stdout.find("T21 assign=36 force=ca"), std::string::npos) << ref_stdout;
    EXPECT_NE(ref_stdout.find("FINAL pos=3 neg=3 edge=6 dyn=1"), std::string::npos) << ref_stdout;
    EXPECT_EQ(r->assertions_failed, 0u);
    EXPECT_EQ(r->assertions_passed, 6u);
    const auto hstats = k.HistoryStats();
    EXPECT_EQ(hstats.static_edge_waiter_entries, 3u);
  }

  // Verify checkpoint save/restore preserves edge-split fanout & dynamic waiter hook flags.
  const auto ckpt_path = tmp.dir / "edge_split.ckpt";
  {
    Kernel k1(*design);
    ASSERT_TRUE(k1.RunUntil(6).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());
  }
  {
    Kernel k2(*design);
    ASSERT_TRUE(k2.LoadCheckpoint(ckpt_path).has_value());
    auto r2 = k2.Run();
    ASSERT_TRUE(r2.has_value()) << r2.error().Format();
    EXPECT_NE(r2->stdout_text.find("DYN_WOKE t=12"), std::string::npos) << r2->stdout_text;
    EXPECT_NE(r2->stdout_text.find("FINAL pos=3 neg=3 edge=6 dyn=1"), std::string::npos)
        << r2->stdout_text;
    EXPECT_EQ(r2->assertions_failed, 0u);
  }
}

// =============================================================================
// 7. Guarded Single-Driver Net Shortcut vs Pull/Supply/Partial-Width Resolution
// =============================================================================

TEST(SvppWaveP1ParallelTest, SingleDriverNetFastPathVsPullSupplyAndPartialSlice) {
  const std::string sv = R"(
module top;
  logic [7:0] drv = 8'hA5;
  logic [3:0] lo_drv = 4'hC;
  logic [7:0] tri_drv = 8'hZZ;
  logic [7:0] sup_drv = 8'hFF;

  // Single full-width drivers eligible for fast path (`wire` and `tri`).
  wire [7:0] w_fast;
  tri  [7:0] t_fast;
  assign w_fast = drv;
  assign t_fast = drv;

  // Nets that MUST stay on full `ResolveTri` path.
  tri0    [7:0] t0_net;
  tri1    [7:0] t1_net;
  supply0 [7:0] s0_net;
  supply1 [7:0] s1_net;
  wire    [7:0] partial_net;

  assign t0_net = tri_drv;
  assign t1_net = tri_drv;
  assign s0_net = sup_drv;
  assign s1_net = 8'h00;
  assign partial_net[3:0] = lo_drv;

  initial begin
    #1;
    $display("P1 w=%h t=%h t0=%h t1=%h s0=%h s1=%h part=%h",
             w_fast, t_fast, t0_net, t1_net, s0_net, s1_net, partial_net);
    drv = 8'b10xz_01zx;
    tri_drv = 8'b1z0z_xz1z;
    lo_drv = 4'h5;
    #1;
    $display("P2 w=%b t=%b t0=%b t1=%b part=%b",
             w_fast, t_fast, t0_net, t1_net, partial_net);
    $finish;
  end
endmodule
)";

  auto design = CompileString("single_driver_net_fastpath.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const RunOutput scalar = RunWithBackend(*design, BackendKind::kCpuScalar, 1u);
  const RunOutput parallel = RunWithBackend(*design, BackendKind::kCpuParallel, 4u);

  EXPECT_EQ(scalar.result.stdout_text, parallel.result.stdout_text);
  EXPECT_NE(scalar.result.stdout_text.find("P1 w=a5 t=a5 t0=00 t1=ff s0=00 s1=ff part=zc"),
            std::string::npos)
      << scalar.result.stdout_text;
  EXPECT_NE(scalar.result.stdout_text.find(
                "P2 w=10xz01zx t=10xz01zx t0=1000x010 t1=1101x111 part=zzzz0101"),
            std::string::npos)
      << scalar.result.stdout_text;
}

// =============================================================================
// 8. Pure Sysfunc Whitelist + `always @*` NBA Latch + Contiguous Comb Chunks
// =============================================================================

TEST(SvppWaveP1ParallelTest, PureSysfuncAndNbaLatchParallelParity) {
  std::string sv = R"(
module sysfunc_latch_lane #(parameter int ID = 0) (
  input  logic        clk,
  input  logic        en,
  input  logic [7:0]  d,
  input  logic [79:0] wide_in,
  output logic [7:0]  comb_out,
  output logic [7:0]  lvl_comb_out,
  output logic [7:0]  lat_q,
  output logic [7:0]  ff_q
);
  always_comb begin
    logic [7:0] s_sum;
    int ones_cnt;
    int log_val;
    int bit_w;
    ones_cnt = $countones(d);
    log_val  = $clog2(wide_in);
    bit_w    = $bits(d);
    s_sum    = ($signed(d) < 0) ? ($unsigned(d) ^ 8'h55) : (d + ID[7:0]);
    comb_out = s_sum ^ {4'd0, $isunknown(d), $onehot(d), $onehot0(d), ones_cnt[0]} ^
               log_val[7:0] ^ bit_w[7:0];
  end

  // Verilog-2001 level-sensitive pure blocking combinational block (`parallel_level_comb`).
  always @* begin
    logic [7:0] tmp;
    tmp = comb_out ^ 8'h3C;
    if (en) begin
      lvl_comb_out = tmp + 8'd1;
    end else begin
      lvl_comb_out = tmp ^ 8'h0F;
    end
  end

  // Level-sensitive clock-gating / transparent latch using NBA `<=` (`parallel_ff_eligible`).
  always @* begin
    if (en) begin
      lat_q <= d ^ comb_out;
    end
  end

  always_ff @(posedge clk) begin
    ff_q <= lat_q + lvl_comb_out;
  end
endmodule

module top;
  logic        clk = 1'b0;
  logic        en = 1'b0;
  logic [7:0]  d = 8'h01;
  logic [79:0] wide_in = 80'd1;

  always #5 clk = ~clk;
)";

  constexpr int kLanes = 48;
  for (int i = 0; i < kLanes; ++i) {
    sv += fmt::format(
        "  logic [7:0] co_{0}, lc_{0}, lq_{0}, fq_{0};\n"
        "  sysfunc_latch_lane #(.ID({0})) u_{0} ("
        ".clk(clk), .en(en), .d(d ^ 8'd{0}), .wide_in(wide_in + 80'd{0}), "
        ".comb_out(co_{0}), .lvl_comb_out(lc_{0}), .lat_q(lq_{0}), .ff_q(fq_{0}));\n",
        i);
  }
  sv += R"(
  initial begin
    #2  en = 1'b1; d = 8'h04; wide_in = 80'h0001_0000_0000_0000_0001;
    #10 en = 1'b0; d = 8'h81; wide_in = 80'd0;
    #10 en = 1'b1; d = 8'b000x_0100; wide_in = 80'h0000_0000_0000_0000_0040;
    #10 en = 1'b1; d = 8'hFF; wide_in = 80'd17;
    #10;
    $display("PAR co0=%h lc0=%h lq0=%h fq0=%h co47=%h lc47=%h lq47=%h fq47=%h",
             co_0, lc_0, lq_0, fq_0, co_47, lc_47, lq_47, fq_47);
    $finish;
  end
endmodule
)";

  auto design = CompileString("pure_sysfunc_nba_latch.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  int comb_elig = 0;
  int level_comb_elig = 0;
  int ff_elig = 0;
  for (size_t i = 0; i < design->processes.size(); ++i) {
    if (plan.parallel_comb_eligible[i]) {
      ++comb_elig;
    }
    if (plan.parallel_level_comb[i]) {
      ++level_comb_elig;
    }
    if (plan.parallel_ff_eligible[i]) {
      ++ff_elig;
    }
  }
  EXPECT_EQ(comb_elig, kLanes) << "Pure sysfunc always_comb lanes must be parallel_comb_eligible";
  EXPECT_EQ(level_comb_elig, kLanes) << "always @* blocking lanes must be parallel_level_comb";
  // Both `always_ff` (kLanes) AND `always @*` NBA latch (kLanes) must route to `ff_wave`.
  EXPECT_EQ(ff_elig, 2 * kLanes) << "always_ff + always @* NBA latch lanes must be ff_eligible";

  const RunOutput scalar = RunWithBackend(*design, BackendKind::kCpuScalar, 1u);
  const RunOutput parallel = RunWithBackend(*design, BackendKind::kCpuParallel, 4u);

  EXPECT_EQ(scalar.result.stdout_text, parallel.result.stdout_text);
  EXPECT_NE(scalar.result.stdout_text.find("PAR "), std::string::npos) << scalar.result.stdout_text;
  ASSERT_EQ(scalar.final_signals.size(), parallel.final_signals.size());
  for (size_t i = 0; i < scalar.final_signals.size(); ++i) {
    EXPECT_EQ(scalar.final_signals[i], parallel.final_signals[i])
        << "signal mismatch at " << design->signals[i].full_path;
  }
}

}  // namespace
