// =============================================================================
// tests/sim/svpp_sim_perf_memory_test.cpp — Sim Performance & Memory Suite
// =============================================================================

/// @file svpp_sim_perf_memory_test.cpp
/// @brief Unit and end-to-end verification of simulation performance and memory
///        optimizations:
///        1. O(1) dedup tables (`fired_sva_clocks`, `pending_cov_samples`,
///           `pending_ff_batches_`, init-time `static_fanout`).
///        2. Mixed GLS/RTL batched FF wakeup (unannotated RTL FFs batched,
///           timing-annotated GLS FFs kept on exact GLS path, dynamic SDF demotion).
///        3. Per-net `GateSwitch` active-feature bypass equivalence & strength queries.
///        4. O(1) named-block disable and O(k) per-waiter IPC cancellation.
///        5. `StateBuffer` per-signal force bitmap & bounded non-fail SVA event retention.
///        6. Fresh temporary dynarray move (`elem_four_state` aware), CRV sub-object
///           graph pruning with `pre_randomize`/`post_randomize`, active-phase
///           sub-bucket telemetry, byte-pressure GC trigger, and memoized XMR/interface
///           resolution during lowering.

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <yyjson.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/sim/crv_port.hpp"
#include "svpp/sim/hvl_heap.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/profiler_debug.hpp"
#include "../../libs/svpp_sim/src/kernel_fastpath_4s_wide.hpp"

namespace {

using svpp::Bit4;
using svpp::Error;
using svpp::Logic4;
using svpp::ObjectId;
using svpp::OkStatus;
using svpp::ProcessId;
using svpp::Result;
using svpp::SignalId;
using svpp::StateBuffer;
using svpp::Status;
using svpp::frontend::CompileString;
using svpp::sim::AssertionEvent;
using svpp::sim::AssertionOutcome;
using svpp::sim::BackendKind;
using svpp::sim::ConstraintSolver;
using svpp::sim::HvlHeap;
using svpp::sim::Kernel;
using svpp::sim::PhaseHook;
using svpp::sim::ProfileReport;
using svpp::sim::RunOptions;
using svpp::sim::SolveOutcome;
using svpp::sim::SolveRequest;
using svpp::sim::SolverSnapshotData;

struct AssertionHookCounter final : PhaseHook {
  uint64_t total_events = 0;
  uint64_t pass_events = 0;
  uint64_t fail_events = 0;

  void OnAssertionEvent(const AssertionEvent& ev) override {
    ++total_events;
    if (ev.outcome == AssertionOutcome::kFail) {
      ++fail_events;
    } else if (ev.outcome == AssertionOutcome::kPass) {
      ++pass_events;
    }
  }
};

class RecordingConstraintSolver final : public ConstraintSolver {
 public:
  std::vector<SolveRequest> requests;

  [[nodiscard]] std::string_view BackendName() const noexcept override { return "mock:recording"; }

  [[nodiscard]] Status RegisterClass(const svpp::ir::ConstraintClassIR& cls) noexcept override {
    registered_.push_back(cls);
    return OkStatus();
  }

  [[nodiscard]] Result<SolveOutcome> Solve(const SolveRequest& req) noexcept override {
    requests.push_back(req);
    SolveOutcome out;
    out.sat = true;
    for (const auto& cc : registered_) {
      if (cc.class_id == req.class_id) {
        for (const auto& f : cc.fields) {
          if (f.qual != svpp::ir::RandQualifier::kNone && !f.is_array) {
            out.assignments.emplace(f.name, Logic4::FromU64(f.width, 7u, f.is_signed));
          }
        }
      }
    }
    for (const auto& f : req.adhoc_fields) {
      if (f.qual != svpp::ir::RandQualifier::kNone && !f.is_array) {
        out.assignments.emplace(f.name, Logic4::FromU64(f.width, 5u, f.is_signed));
      }
    }
    return out;
  }

  void SetSeed(uint32_t seed) noexcept override { seed_ = seed; }
  [[nodiscard]] uint32_t Seed() const noexcept override { return seed_; }
  void ResetObjectState(ObjectId) noexcept override {}
  [[nodiscard]] std::shared_ptr<const SolverSnapshotData> CaptureSnapshot() const noexcept override {
    return nullptr;
  }
  void RestoreSnapshot(const std::shared_ptr<const SolverSnapshotData>&) noexcept override {}
  [[nodiscard]] const std::vector<SolveOutcome>& RecentUnsatDiagnostics() const noexcept override {
    return empty_unsat_;
  }

 private:
  uint32_t seed_ = 1u;
  std::vector<svpp::ir::ConstraintClassIR> registered_;
  std::vector<SolveOutcome> empty_unsat_;
};

// =============================================================================
// 1. StateBuffer Per-Signal Force Bitmap
// =============================================================================

TEST(SvppSimPerfMemoryTest, StateBufferForceBitmapAndFastDeposit) {
  StateBuffer buf;
  constexpr uint32_t kNumSigs = 512u;
  std::vector<SignalId> sigs;
  sigs.reserve(kNumSigs);
  for (uint32_t i = 0u; i < kNumSigs; ++i) {
    const uint32_t w = (i % 5u == 0u) ? 96u : ((i % 2u == 0u) ? 32u : 8u);
    const bool four_state = (i % 3u != 0u);
    const SignalId sid = buf.AddSignal(w, false, four_state, Logic4::Zero(w, false));
    ASSERT_TRUE(sid.IsValid());
    sigs.push_back(sid);
  }

  EXPECT_FALSE(buf.HasAnyActiveForce());
  EXPECT_EQ(buf.ForcedSignalCount(), 0u);

  // Force one narrow signal and one wide multi-word signal slice.
  ASSERT_TRUE(buf.Force(sigs[10], Logic4::FromU64(96u, 0xCAFEu, false)).value());
  ASSERT_TRUE(buf.ForceSlice(sigs[77], 2u, 4u, Logic4::FromU64(4u, 0xAu, false)).value());
  EXPECT_TRUE(buf.HasAnyActiveForce());
  EXPECT_EQ(buf.ForcedSignalCount(), 2u);
  EXPECT_TRUE(buf.IsForced(sigs[10]));
  EXPECT_TRUE(buf.IsForced(sigs[77]));
  EXPECT_FALSE(buf.IsForced(sigs[0]));
  EXPECT_FALSE(buf.IsForced(sigs[511]));

  // DepositWithChange on an unforced signal takes the fast unforced path and returns exact change.
  Logic4 prev_eff;
  Logic4 cur_eff;
  const auto ch_unforced =
      buf.DepositWithChange(sigs[12], Logic4::FromU64(32u, 0x12345678u, false), prev_eff, cur_eff);
  ASSERT_TRUE(ch_unforced.has_value());
  EXPECT_TRUE(*ch_unforced);
  EXPECT_EQ(prev_eff.ToU64().value_or(1u), 0u);
  EXPECT_EQ(cur_eff.ToU64().value_or(0u), 0x12345678u);

  // DepositWithChange on fully forced signal does not change effective value.
  const auto ch_forced =
      buf.DepositWithChange(sigs[10], Logic4::FromU64(96u, 0x9999u, false), prev_eff, cur_eff);
  ASSERT_TRUE(ch_forced.has_value());
  EXPECT_FALSE(*ch_forced);
  EXPECT_EQ(buf.ReadEffective(sigs[10])->ToU64().value_or(0u), 0xCAFEu);
  EXPECT_EQ(buf.ReadDriven(sigs[10])->ToU64().value_or(0u), 0x9999u);

  // Sync into a secondary buffer (via state_buffer_dirty.cpp) preserves exact force visibility.
  StateBuffer shadow;
  shadow.CopySignalPlanesFrom(buf);
  EXPECT_TRUE(shadow.IsForced(sigs[10]));
  EXPECT_TRUE(shadow.IsForced(sigs[77]));
  EXPECT_FALSE(shadow.IsForced(sigs[12]));
  EXPECT_EQ(shadow.ForcedSignalCount(), 2u);
  EXPECT_EQ(shadow.ReadEffective(sigs[10])->ToU64().value_or(0u), 0xCAFEu);

  // Release slice partially, then fully, verifying bitmap updates accurately.
  ASSERT_TRUE(buf.ReleaseSlice(sigs[77], 2u, 2u).has_value());
  EXPECT_TRUE(buf.IsForced(sigs[77]));
  EXPECT_EQ(buf.ForcedSignalCount(), 2u);
  ASSERT_TRUE(buf.ReleaseSlice(sigs[77], 4u, 2u).has_value());
  EXPECT_FALSE(buf.IsForced(sigs[77]));
  EXPECT_EQ(buf.ForcedSignalCount(), 1u);

  // Release remaining forced signal and verify underlying driven value surfaces.
  ASSERT_TRUE(buf.Release(sigs[10]).value());
  EXPECT_FALSE(buf.IsForced(sigs[10]));
  EXPECT_EQ(buf.ForcedSignalCount(), 0u);
  EXPECT_FALSE(buf.HasAnyActiveForce());
  EXPECT_EQ(buf.ReadEffective(sigs[10])->ToU64().value_or(0u), 0x9999u);
}

// =============================================================================
// 2. Bounded Non-Fail SVA Event Retention (Exact Counters, All Fails, All Hooks)
// =============================================================================

TEST(SvppSimPerfMemoryTest, BoundedNonFailSvaEventRetentionAndExactCounters) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 0;
  logic en = 1;
  logic ok = 1;
  int cyc = 0;

  always #5 clk = ~clk;

  always @(posedge clk) begin
    cyc <= cyc + 1;
    ok <= !((cyc == 100) || (cyc == 1500) || (cyc == 3000) || (cyc == 4500) || (cyc == 4900));
    if (cyc >= 5000) $finish;
  end

  p_ok: assert property (@(posedge clk) en |-> ok);
endmodule
)sv";

  auto design = CompileString("sva_bounded.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  auto run_mode = [&](BackendKind backend) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = (backend == BackendKind::kCpuParallel) ? 2u : 1u;
    opts.max_nonfail_assertion_events = 4096u;
    Kernel k(*design, opts);
    AssertionHookCounter hook;
    k.SetPhaseHook(&hook);
    auto res = k.Run();
    return std::make_pair(std::move(res), hook);
  };

  auto [scalar_res, scalar_hook] = run_mode(BackendKind::kCpuScalar);
  auto [par_res, par_hook] = run_mode(BackendKind::kCpuParallel);
  ASSERT_TRUE(scalar_res.has_value()) << scalar_res.error().message;
  ASSERT_TRUE(par_res.has_value()) << par_res.error().message;

  EXPECT_GE(scalar_res->assertions_passed, 4990u);
  EXPECT_EQ(scalar_res->assertions_failed, 5u);
  EXPECT_EQ(scalar_res->assertions_passed, par_res->assertions_passed);
  EXPECT_EQ(scalar_res->assertions_failed, par_res->assertions_failed);

  // Hook must see every single pass and fail event.
  EXPECT_EQ(scalar_hook.pass_events, scalar_res->assertions_passed);
  EXPECT_EQ(scalar_hook.fail_events, 5u);
  EXPECT_EQ(par_hook.pass_events, par_res->assertions_passed);
  EXPECT_EQ(par_hook.fail_events, 5u);

  // Retained non-fail events are bounded (<= 4096), while ALL failures are retained.
  size_t retained_nonfail = 0u;
  size_t retained_fail = 0u;
  for (const AssertionEvent& ev : scalar_res->assertion_events) {
    if (ev.outcome == AssertionOutcome::kFail) {
      ++retained_fail;
    } else {
      ++retained_nonfail;
    }
  }
  EXPECT_EQ(retained_nonfail, 4096u);
  EXPECT_EQ(retained_fail, 5u);
  EXPECT_EQ(scalar_res->assertion_events.size(), par_res->assertion_events.size());
}

// =============================================================================
// 3. Mixed GLS/RTL Batched FF Wakeup (Specify + Timing Check + Unannotated FFs)
// =============================================================================

TEST(SvppSimPerfMemoryTest, GlsBatchedFfWakeupMixedAnnotatedAndUnannotated) {
  std::string sv = R"sv(
`timescale 1ns/1ps
module dff_gls (input logic clk, input logic d, output logic q);
  reg q_int = 1'b0;
  assign q = q_int;
  always @(posedge clk) q_int <= d;
  specify
    (posedge clk => (q : d)) = (2, 2);
    $setup(d, posedge clk, 3);
  endspecify
endmodule

module rtl_bank #(parameter int N = 32) (
  input logic clk,
  input logic rst_n,
  output logic [31:0] sum
);
  logic [7:0] reg_q [0:N-1];
  genvar gi;
  generate
    for (gi = 0; gi < N; gi = gi + 1) begin : g_ff
      always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) reg_q[gi] <= gi[7:0];
        else        reg_q[gi] <= reg_q[gi] + 8'd1;
      end
    end
  endgenerate
  integer k;
  always_comb begin
    sum = 32'd0;
    for (k = 0; k < N; k = k + 1) sum = sum + {24'd0, reg_q[k]};
  end
endmodule

module top;
  logic rtl_clk = 0;
  logic gls_clk = 0;
  logic rst_n = 0;
  logic gls_d = 0;
  wire gls_q;
  logic [31:0] rtl_sum;
  logic gls_q_before_delay = 0;
  logic gls_q_after_delay = 0;

  dff_gls u_gls (.clk(gls_clk), .d(gls_d), .q(gls_q));
  rtl_bank #(32) u_rtl (.clk(rtl_clk), .rst_n(rst_n), .sum(rtl_sum));

  always #5 rtl_clk = ~rtl_clk;

  initial begin
    #12 rst_n = 1;
    // Clean setup: d changes 5ns before posedge gls_clk (limit is 3ns).
    #10 gls_d = 1;
    #5  gls_clk = 1;
    #1  gls_q_before_delay = gls_q;  // Still 0 before 2ns specify delay.
    #3  gls_q_after_delay = gls_q;   // Now 1 after 2ns specify delay.
    #5  gls_clk = 0;
    // Setup violation: d changes 1ns before posedge gls_clk (< 3ns).
    #4  gls_d = 0;
    #1  gls_clk = 1;
    #20 $finish;
  end
endmodule
)sv";

  auto design = CompileString("gls_mixed_batch_ff.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().message;

  auto run_mode = [&](BackendKind backend) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = (backend == BackendKind::kCpuParallel) ? 2u : 1u;
    opts.max_nonfail_assertion_events = 4096u;
    Kernel k(*design, opts);
    auto res = k.Run();
    const auto sum_sid = design->FindSignal("top.rtl_sum");
    const auto before_sid = design->FindSignal("top.gls_q_before_delay");
    const auto after_sid = design->FindSignal("top.gls_q_after_delay");
    uint64_t sum_v = sum_sid ? k.State().ReadEffective(*sum_sid)->ToU64().value_or(0u) : 0u;
    uint64_t bef_v = before_sid ? k.State().ReadEffective(*before_sid)->ToU64().value_or(2u) : 2u;
    uint64_t aft_v = after_sid ? k.State().ReadEffective(*after_sid)->ToU64().value_or(2u) : 2u;
    const auto gls_stats = k.GlsStats();
    return std::tuple{std::move(res), sum_v, bef_v, aft_v, gls_stats};
  };

  auto [s_res, s_sum, s_bef, s_aft, s_gls] = run_mode(BackendKind::kCpuScalar);
  auto [p_res, p_sum, p_bef, p_aft, p_gls] = run_mode(BackendKind::kCpuParallel);
  ASSERT_TRUE(s_res.has_value()) << s_res.error().message;
  ASSERT_TRUE(p_res.has_value()) << p_res.error().message;

  EXPECT_EQ(s_bef, 0u);
  EXPECT_EQ(s_aft, 1u);
  EXPECT_GT(s_sum, 0u);
  EXPECT_EQ(s_gls.timing_violations, 1u);
  EXPECT_EQ(s_sum, p_sum);
  EXPECT_EQ(s_bef, p_bef);
  EXPECT_EQ(s_aft, p_aft);
  EXPECT_EQ(s_gls.timing_violations, p_gls.timing_violations);
  EXPECT_EQ(s_gls.path_delays_scheduled, p_gls.path_delays_scheduled);
}

// =============================================================================
// 4. Per-Net GateSwitch Bypass Equivalence & Strength Reflection
// =============================================================================

TEST(SvppSimPerfMemoryTest, GateSwitchPerNetBypassEquivalenceAndStrength) {
  constexpr std::string_view kSv = R"sv(
module top;
  // Active gate/switch features (instantiates GateSwitchEngine).
  wire pull_net;
  pullup (weak1) u_pu(pull_net);

  wire a_bus, b_bus;
  alias a_bus = b_bus;
  logic drv_a = 1'b1;
  assign a_bus = drv_a;

  // Ordinary single- and multi-driver wires that should bypass GateSwitchEngine cleanly.
  logic [7:0] src0 = 8'h3C;
  logic [7:0] src1 = 8'hA5;
  wire [7:0] plain_w0 = src0;
  wire [7:0] plain_w1;
  assign plain_w1 = src1;

  wand [7:0] wired_and;
  assign wired_and = 8'hF0;
  assign wired_and = 8'h3C;

  wor [7:0] wired_or;
  assign wired_or = 8'h0F;
  assign wired_or = 8'h30;

  logic [7:0] obs_w0, obs_w1, obs_and, obs_or;
  logic obs_pull, obs_alias;

  initial begin
    #5;
    obs_w0 = plain_w0;
    obs_w1 = plain_w1;
    obs_and = wired_and;
    obs_or = wired_or;
    obs_pull = pull_net;
    obs_alias = b_bus;
    #5;
    src0 = 8'h55;
    drv_a = 1'b0;
    #5;
    obs_w0 = plain_w0;
    obs_alias = b_bus;
  end
endmodule
)sv";

  auto design = CompileString("gateswitch_bypass.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  auto read_u64 = [&](std::string_view name) -> uint64_t {
    const auto sid = design->FindSignal(name);
    EXPECT_TRUE(sid.has_value()) << name;
    return sid ? k.State().ReadEffective(*sid)->ToU64().value_or(UINT64_MAX) : UINT64_MAX;
  };
  EXPECT_EQ(read_u64("top.obs_w0"), 0x55u);
  EXPECT_EQ(read_u64("top.obs_w1"), 0xA5u);
  EXPECT_EQ(read_u64("top.obs_and"), 0x30u);
  EXPECT_EQ(read_u64("top.obs_or"), 0x3Fu);
  EXPECT_EQ(read_u64("top.obs_pull"), 1u);
  EXPECT_EQ(read_u64("top.obs_alias"), 0u);

  // VPI strength reflection must work on BOTH active pullup nets AND bypassed plain wires.
  const auto pull_sid = design->FindSignal("top.pull_net");
  const auto plain_sid = design->FindSignal("top.plain_w0");
  ASSERT_TRUE(pull_sid.has_value());
  ASSERT_TRUE(plain_sid.has_value());
  const auto pull_str = k.GetSignalBitStrength(*pull_sid, 0u);
  const auto plain_str = k.GetSignalBitStrength(*plain_sid, 0u);
  ASSERT_TRUE(pull_str.has_value());
  ASSERT_TRUE(plain_str.has_value());
  EXPECT_EQ(pull_str->val, Bit4::kOne);
  EXPECT_EQ(plain_str->val, Bit4::kOne);
  EXPECT_EQ(plain_str->s1, 6u);  // Strong1 on ordinary driven wire bit 0 of 0x55.
}

// =============================================================================
// 5. O(1) DisableNamedBlock & Per-Waiter IPC CancelWaiter
// =============================================================================

TEST(SvppSimPerfMemoryTest, HvlHeapPerWaiterCancelAndRebuildConsistency) {
  HvlHeap heap;
  constexpr uint32_t kNumObjects = 256u;
  std::vector<uint32_t> evs, sems, mbs;
  for (uint32_t i = 0u; i < kNumObjects; ++i) {
    evs.push_back(heap.AllocEvent());
    sems.push_back(heap.AllocSemaphore(0));
    mbs.push_back(heap.AllocMailbox(1));
  }
  const ProcessId p1(10u);
  const ProcessId p2(20u);
  heap.AddEventWaiter(evs[17], p1);
  heap.AddSemaphoreWaiter(sems[42], p1, 1);
  heap.AddSemaphoreWaiter(sems[42], p2, 1);
  heap.AddMailboxGetWaiter(mbs[99], p1);
  heap.AddMailboxPutWaiter(mbs[123], p1);

  std::vector<uint32_t> affected_sems;
  heap.CancelWaiterCollectingSemaphores(p1, &affected_sems);
  EXPECT_TRUE(heap.GetEvent(evs[17])->waiters.empty());
  ASSERT_EQ(heap.GetSemaphore(sems[42])->waiters.size(), 1u);
  EXPECT_EQ(heap.GetSemaphore(sems[42])->waiters.front().proc, p2);
  EXPECT_TRUE(heap.GetMailbox(mbs[99])->get_waiters.empty());
  EXPECT_TRUE(heap.GetMailbox(mbs[123])->put_waiters.empty());
  ASSERT_EQ(affected_sems.size(), 1u);
  EXPECT_EQ(affected_sems[0], sems[42]);

  // Simulate checkpoint restore rebuilding the reverse index and cancelling p2.
  heap.RebuildFreeListsAndStats();
  heap.CancelWaiter(p2);
  EXPECT_TRUE(heap.GetSemaphore(sems[42])->waiters.empty());
}

TEST(SvppSimPerfMemoryTest, DisableNamedBlockAndForkIpcCancelEndToEnd) {
  constexpr std::string_view kSv = R"sv(
module top;
  semaphore sem;
  mailbox #(int) mb;
  event ev;
  int disabled_count = 0;
  int second_waiter_acquired = 0;
  int after_named_disable = 0;

  initial begin
    sem = new(1);
    mb = new(1);

    // Spawn a named block that blocks on an event, then disable it from another process.
    fork
      begin : worker_blk
        @(ev);
        disabled_count = 999;
      end
      begin
        #5;
        disable worker_blk;
        #5;
        -> ev;
        #5;
        after_named_disable = 1;
      end
    join

    // Acquire the sole semaphore key; queue waiter A (2 keys) then waiter B (1 key).
    // Killing waiter A via `disable fork` must cancel A and allow B to acquire once released!
    sem.get(1);
    fork
      begin
        fork
          begin
            sem.get(2);
          end
        join_none
        #2;
        disable fork;
      end
      begin
        #4;
        sem.get(1);
        second_waiter_acquired = 1;
      end
      begin
        #6;
        sem.put(1);
      end
    join
  end
endmodule
)sv";

  auto design = CompileString("disable_ipc_cancel.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.disabled_count"))->ToU64().value_or(1),
            0u);
  EXPECT_EQ(
      k.State().ReadEffective(*design->FindSignal("top.after_named_disable"))->ToU64().value_or(0),
      1u);
  EXPECT_EQ(
      k.State().ReadEffective(*design->FindSignal("top.second_waiter_acquired"))->ToU64().value_or(0),
      1u);
}

// =============================================================================
// 6. Fresh Temp DynArray Move (4-State Aware & Alias Safe)
// =============================================================================

TEST(SvppSimPerfMemoryTest, FreshTempDynArrayMoveFourStateAwareAndAliasSafe) {
  constexpr std::string_view kSv = R"sv(
module top;
  bit [31:0] a2[];
  bit [31:0] b2[];
  logic [31:0] a4[];
  logic [31:0] b4[];
  int ok_move_2s = 0;
  int ok_move_4s_x = 0;
  int ok_cross_2s_fold = 0;
  int ok_alias_safe = 0;
  int ok_func_ret = 0;

  function automatic bit [31:0] make_seq(int n);
    bit [31:0] tmp[];
    tmp = new[n];
    for (int i = 0; i < n; i++) tmp[i] = i * 3 + 1;
    return tmp[n - 1];
  endfunction

  initial begin
    // Fresh 2-state new[] and literal move.
    a2 = new[16];
    a2[0] = 32'd11;
    a2[15] = 32'd99;
    b2 = '{32'd10, 32'd20, 32'd30};
    ok_move_2s = (a2.size() == 16 && a2[0] == 11 && a2[15] == 99 && b2.size() == 3 && b2[2] == 30);

    // Fresh 4-state new[] must retain X elements!
    a4 = new[8];
    ok_move_4s_x = (a4.size() == 8 && (a4[0] === 32'hxxxx_xxxx));

    // Assigning 4-state dynarray into 2-state dynarray must fold X -> 0 (not steal 4-state slot).
    a4[1] = 32'h0000_005A;
    b2 = a4;
    ok_cross_2s_fold = (b2.size() == 8 && b2[0] === 32'd0 && b2[1] === 32'h5A);

    // Value-semantic alias safety: mutating `b4` after `b4 = a4` must not mutate `a4`.
    b4 = a4;
    b4[1] = 32'hDEAD_BEEF;
    ok_alias_safe = (a4[1] === 32'h5A && b4[1] === 32'hDEAD_BEEF);

    ok_func_ret = (make_seq(10) == 28);
  end
endmodule
)sv";

  auto design = CompileString("dynarray_fresh_move.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  auto check_ok = [&](std::string_view name) {
    const auto sid = design->FindSignal(name);
    ASSERT_TRUE(sid.has_value()) << name;
    EXPECT_EQ(k.State().ReadEffective(*sid)->ToU64().value_or(0u), 1u) << name;
  };
  check_ok("top.ok_move_2s");
  check_ok("top.ok_move_4s_x");
  check_ok("top.ok_cross_2s_fold");
  check_ok("top.ok_alias_safe");
  check_ok("top.ok_func_ret");
}

// =============================================================================
// 7. Randomize Sub-Object Graph Pruning & IEEE §18.6.1 Hook Preservation
// =============================================================================

TEST(SvppSimPerfMemoryTest, RandomizeSubObjectPruningWithPrePostHooks) {
  constexpr std::string_view kSv = R"sv(
module top;
  class UnusedLeaf;
    int heavy_a = 11;
    int heavy_b = 22;
  endclass

  class UnusedEnv;
    UnusedLeaf leaf;
    int env_id = 77;
    function new();
      leaf = new();
    endfunction
  endclass

  class UsedCfg;
    int max_addr = 32;
  endclass

  class HookChild;
    int pre_cnt = 0;
    int post_cnt = 0;
    function void pre_randomize();
      pre_cnt = pre_cnt + 1;
    endfunction
    function void post_randomize();
      post_cnt = post_cnt + 1;
    endfunction
  endclass

  class Packet;
    rand bit [7:0] addr;
    UsedCfg used_cfg;
    UnusedEnv unused_env;
    rand HookChild hook_child;

    constraint c_limit { addr < used_cfg.max_addr; }

    function new();
      used_cfg = new();
      unused_env = new();
      hook_child = new();
    endfunction
  endclass

  int rand_ok = 0;
  int hook_pre = 0;
  int hook_post = 0;

  initial begin
    automatic Packet p = new();
    rand_ok = p.randomize();
    hook_pre = p.hook_child.pre_cnt;
    hook_post = p.hook_child.post_cnt;
  end
endmodule
)sv";

  svpp::frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  auto design = CompileString("crv_subobj_prune.sv", std::string(kSv), copts);
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  RecordingConstraintSolver solver;
  k.SetConstraintSolver(&solver);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.rand_ok"))->ToU64().value_or(0u), 1u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.hook_pre"))->ToU64().value_or(0u), 1u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.hook_post"))->ToU64().value_or(0u),
            1u);

  ASSERT_EQ(solver.requests.size(), 1u);
  const SolveRequest& req = solver.requests[0];
  // Constraint-referenced `used_cfg.max_addr` MUST be snapshotted for the solver.
  EXPECT_TRUE(req.state_values.contains("used_cfg.max_addr"));
  // Unreferenced non-rand `unused_env` and its `leaf` MUST be pruned completely!
  for (const auto& [kname, v] : req.state_values) {
    (void)v;
    EXPECT_EQ(kname.find("unused_env"), std::string::npos) << "leaked pruned field: " << kname;
  }
  for (const auto& f : req.adhoc_fields) {
    EXPECT_EQ(f.name.find("unused_env"), std::string::npos) << "leaked pruned adhoc: " << f.name;
  }
}

// =============================================================================
// 8. Byte-Pressure GC Trigger (EstimatedBytes Watermark)
// =============================================================================

TEST(SvppSimPerfMemoryTest, BytePressureGcTriggerReclaimsLargeTemporaries) {
  constexpr std::string_view kSv = R"sv(
module top;
  byte buf_arr[];
  int checksum = 0;

  initial begin
    for (int i = 0; i < 24; i++) begin
      buf_arr = new[131072];
      buf_arr[0] = i[7:0];
      checksum = checksum + buf_arr[0];
    end
  end
endmodule
)sv";

  auto design = CompileString("gc_byte_pressure.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  RunOptions opts;
  opts.enable_hvl_gc = true;
  opts.hvl_gc_threshold = 100000u;                    // Never reached by only 24 allocations.
  opts.max_mem_bytes_override = 2u * 1024u * 1024u;   // 2 MiB cap -> byte-pressure GC must reclaim!

  Kernel k(*design, opts);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.checksum"))->ToU64().value_or(0u),
            276u);

  const ProfileReport rep = k.CaptureProfileReport();
  EXPECT_GT(rep.gc_stats.collections, 0u);
  EXPECT_GT(rep.gc_stats.reclaimed_containers, 0u);
}

// =============================================================================
// 9. Active-Phase Sub-Bucket Telemetry & JSON Schema Compatibility
// =============================================================================

TEST(SvppSimPerfMemoryTest, ActivePhaseSubBucketTelemetryAndJsonSchema) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 0;
  logic [7:0] q = 0;
  wire [7:0] w_sum;
  wire [7:0] w_multi;
  event ev;
  int hvl_steps = 0;

  always #5 clk = ~clk;
  assign w_sum = q + 8'd1;
  assign w_multi = q;
  assign w_multi = q;

  always_ff @(posedge clk) q <= w_sum;

  initial begin
    fork
      begin
        @(ev);
        hvl_steps = hvl_steps + 1;
      end
      begin
        #15;
        -> ev;
        #20;
        $finish;
      end
    join
  end
endmodule
)sv";

  auto design = CompileString("phase_sub_buckets.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  RunOptions opts;
  opts.profile.phase_profile = true;
  Kernel k(*design, opts);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  const ProfileReport rep = k.CaptureProfileReport();
  EXPECT_TRUE(rep.phase_stats.enabled);
  EXPECT_GT(rep.phase_stats.active_eval_calls, 0u);
  EXPECT_GT(rep.phase_stats.active_comb_eval_calls, 0u);
  EXPECT_GT(rep.phase_stats.active_ff_eval_calls, 0u);
  EXPECT_GT(rep.phase_stats.active_hvl_exec_calls, 0u);
  EXPECT_GT(rep.phase_stats.active_net_resolve_calls, 0u);
  EXPECT_GT(rep.phase_stats.active_clocking_wakeup_calls, 0u);

  // Verify JSON schema preserves all existing keys AND adds new active sub-bucket keys.
  const std::string json = rep.ToJson();
  yyjson_doc* doc = yyjson_read(json.data(), json.size(), 0);
  ASSERT_NE(doc, nullptr);
  yyjson_val* root = yyjson_doc_get_root(doc);
  yyjson_val* ps = yyjson_obj_get(root, "phase_stats");
  ASSERT_NE(ps, nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_eval_ns"), nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_eval_calls"), nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_comb_eval_ns"), nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_comb_eval_calls"), nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_ff_eval_ns"), nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_ff_eval_calls"), nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_hvl_exec_ns"), nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_hvl_exec_calls"), nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_net_resolve_ns"), nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_net_resolve_calls"), nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_clocking_wakeup_ns"), nullptr);
  EXPECT_NE(yyjson_obj_get(ps, "active_clocking_wakeup_calls"), nullptr);
  yyjson_doc_free(doc);

  const std::string txt = rep.ToText();
  EXPECT_NE(txt.find("comb_rtl:"), std::string::npos);
  EXPECT_NE(txt.find("ff_wave:"), std::string::npos);
  EXPECT_NE(txt.find("hvl_exec:"), std::string::npos);
  EXPECT_NE(txt.find("net_resolve:"), std::string::npos);
  EXPECT_NE(txt.find("clk_wakeup:"), std::string::npos);
}

// =============================================================================
// 10. Memoized Hierarchical & Interface Member Lowering
// =============================================================================

TEST(SvppSimPerfMemoryTest, MemoizedHierAndInterfaceResolutionLowering) {
  constexpr std::string_view kSv = R"sv(
interface bus_if;
  logic [15:0] data;
  logic valid;
endinterface

module producer (bus_if b);
  initial begin
    b.data = 16'h1234;
    b.valid = 1'b1;
    #10;
    b.data = 16'h5678;
  end
endmodule

module consumer (bus_if b, output logic [15:0] out_v);
  wire [15:0] d0 = b.data;
  wire [15:0] d1 = b.data;
  wire [15:0] d2 = b.valid ? (d0 ^ d1 ^ b.data) : 16'h0000;
  assign out_v = d2;
endmodule

module top;
  bus_if u_bus();
  logic [15:0] out_v;
  logic [15:0] xmr_obs;

  producer u_prod(.b(u_bus));
  consumer u_cons(.b(u_bus), .out_v(out_v));

  always @(*) begin
    xmr_obs = u_bus.valid ? (u_bus.data + u_cons.out_v - u_bus.data) : 16'h0;
  end

  initial begin
    #20;
  end
endmodule
)sv";

  auto design = CompileString("memoized_xmr_iface.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.out_v"))->ToU64().value_or(0u),
            0x5678u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.xmr_obs"))->ToU64().value_or(0u),
            0x5678u);
}

// =============================================================================
// 11. Edge-Case Soundness Regression Tests
// =============================================================================

TEST(SvppSimPerfMemoryTest, RandomizeAliasedSubObjectNotPruned) {
  constexpr std::string_view kSv = R"sv(
module top;
  class CfgRand;
    rand bit [7:0] val;
    int pre_cnt = 0;
    function void pre_randomize();
      pre_cnt = pre_cnt + 1;
    endfunction
  endclass

  class CfgRef;
    int limit = 42;
  endclass

  class HolderRand;
    CfgRand m_unused;
    rand CfgRand m_cfg;
    rand bit [7:0] x;
    constraint c_x { x < 100; }
    function new();
      CfgRand c = new();
      m_unused = c;
      m_cfg = c;
    endfunction
  endclass

  class HolderRef;
    CfgRef m_unused;
    CfgRef m_ref;
    rand bit [7:0] y;
    constraint c_y { y < m_ref.limit; }
    function new();
      CfgRef c = new();
      m_unused = c;
      m_ref = c;
    endfunction
  endclass

  int ok_rand = 0;
  int ok_ref = 0;
  int pre_hits = 0;

  initial begin
    automatic HolderRand hr = new();
    automatic HolderRef hf = new();
    ok_rand = hr.randomize();
    pre_hits = hr.m_cfg.pre_cnt;
    ok_ref = hf.randomize();
  end
endmodule
)sv";

  svpp::frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  auto design = CompileString("crv_aliased_subobj.sv", std::string(kSv), copts);
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  RecordingConstraintSolver solver;
  k.SetConstraintSolver(&solver);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.ok_rand"))->ToU64().value_or(0u), 1u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.ok_ref"))->ToU64().value_or(0u), 1u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.pre_hits"))->ToU64().value_or(0u), 1u);

  ASSERT_EQ(solver.requests.size(), 2u);
  bool found_cfg_val = false;
  for (const auto& f : solver.requests[0].adhoc_fields) {
    if (f.name == "m_cfg.val") {
      found_cfg_val = true;
    }
  }
  EXPECT_TRUE(found_cfg_val) << "aliased rand field m_cfg.val was wrongly pruned";
  EXPECT_TRUE(solver.requests[1].state_values.contains("m_ref.limit"))
      << "aliased constraint-referenced m_ref.limit was wrongly pruned";
}

TEST(SvppSimPerfMemoryTest, MemoizedXmrPackageShadowingAndLocalImport) {
  constexpr std::string_view kSv = R"sv(
package pkg_a;
  typedef struct {
    int x;
  } box_t;
  box_t u = '{x: 111};
  function automatic int read_pkg_a();
    return u.x;
  endfunction
endpackage

package pkg_b;
  function automatic int read_pkg_b_local_import();
    import pkg_a::*;
    return u.x;
  endfunction
  function automatic int read_pkg_b_xmr();
    return u.x;
  endfunction
endpackage

module u;
  int x = 222;
endmodule

module top;
  int v_a = 0;
  int v_b_imp = 0;
  int v_b_xmr = 0;

  initial begin
    v_a = pkg_a::read_pkg_a();
    v_b_imp = pkg_b::read_pkg_b_local_import();
    v_b_xmr = pkg_b::read_pkg_b_xmr();
  end
endmodule
)sv";

  auto design = CompileString("xmr_pkg_shadow_cache.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.v_a"))->ToU64().value_or(0u), 111u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.v_b_imp"))->ToU64().value_or(0u),
            111u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.v_b_xmr"))->ToU64().value_or(0u),
            222u);
}

TEST(SvppSimPerfMemoryTest, FreshTempDynArrayReturnEscapeForkJoinNone) {
  constexpr std::string_view kSv = R"sv(
module top;
  typedef bit [31:0] u32_da_t[];
  u32_da_t dst;
  bit [31:0] child_seen = 0;
  bit [31:0] caller_seen = 0;

  function automatic u32_da_t make_escaped();
    make_escaped = new[2];
    make_escaped[0] = 32'h1111_2222;
    make_escaped[1] = 32'h3333_4444;
    fork
      begin
        #5;
        child_seen = make_escaped[0];
        make_escaped[0] = 32'h9999_AAAA;
      end
    join_none
  endfunction

  initial begin
    dst = make_escaped();
    dst[0] = 32'hDEAD_BEEF;
    #10;
    caller_seen = dst[0];
  end
endmodule
)sv";

  auto design = CompileString("dynarray_ret_fork_escape.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.child_seen"))->ToU64().value_or(0u),
            0x11112222u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.caller_seen"))->ToU64().value_or(0u),
            0xDEADBEEFu);
}

TEST(SvppSimPerfMemoryTest, DynamicPutGateSwitchNetDelayOnBypassedNetTurnoff) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module top;
  wire dummy_pull;
  pullup u_pu(dummy_pull);

  logic drv = 1'bz;
  wire plain_w;
  assign plain_w = drv;

  initial begin
    #5  drv = 1'b1;
    #10 drv = 1'bz;
    #10 drv = 1'b0;
    #10 $finish;
  end
endmodule
)sv";

  auto design = CompileString("gateswitch_dynamic_bypass_delay.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;
  const auto w_sid = design->FindSignal("top.plain_w");
  ASSERT_TRUE(w_sid.has_value());

  Kernel k(*design);
  // Run past t=5 (z -> 1 while plain_w is bypassed).
  ASSERT_TRUE(k.RunUntil(10u).has_value());
  EXPECT_EQ(k.State().ReadEffective(*w_sid)->Bit(0u), Bit4::kOne);

  // Dynamically install #(rise=2, fall=3, turnoff=4) net delay on previously bypassed net.
  svpp::ir::DelayTuple tup;
  tup.values.push_back(svpp::ir::DelayTriplet::Single(2.0));
  tup.values.push_back(svpp::ir::DelayTriplet::Single(3.0));
  tup.values.push_back(svpp::ir::DelayTriplet::Single(4.0));
  ASSERT_TRUE(k.PutGateSwitchNetDelay(*w_sid, tup, 1.0, false));

  // At t=15 drv goes 1 -> z; turnoff=4ns -> must still be 1 at t=17, then z at t=20!
  ASSERT_TRUE(k.RunUntil(17u).has_value());
  EXPECT_EQ(k.State().ReadEffective(*w_sid)->Bit(0u), Bit4::kOne);
  ASSERT_TRUE(k.RunUntil(20u).has_value());
  EXPECT_EQ(k.State().ReadEffective(*w_sid)->Bit(0u), Bit4::kZ);

  // At t=25 drv goes z -> 0; fall=3ns -> still z at t=26, then 0 at t=30.
  ASSERT_TRUE(k.RunUntil(26u).has_value());
  EXPECT_EQ(k.State().ReadEffective(*w_sid)->Bit(0u), Bit4::kZ);
  ASSERT_TRUE(k.RunUntil(30u).has_value());
  EXPECT_EQ(k.State().ReadEffective(*w_sid)->Bit(0u), Bit4::kZero);
}

TEST(SvppSimPerfMemoryTest, StateBufferCopySignalPlanesSizeMismatchForceBitmap) {
  auto make_buf = [](uint32_t n) {
    StateBuffer b;
    for (uint32_t i = 0u; i < n; ++i) {
      EXPECT_TRUE(b.AddSignal(32u, false, true, Logic4::Zero(32u, false)).IsValid());
    }
    return b;
  };

  StateBuffer dst = make_buf(4u);
  StateBuffer mid = make_buf(2u);
  StateBuffer src_b = make_buf(4u);

  const SignalId s0(0u);
  const SignalId s1(1u);
  ASSERT_TRUE(dst.Force(s0, Logic4::FromU64(32u, 0xAAu, false)).value());
  ASSERT_TRUE(src_b.Force(s1, Logic4::FromU64(32u, 0xBBu, false)).value());

  // (4, 4) -> (2, 2) -> (4, 4) with a different forced signal must never reuse stale bitmap!
  dst.CopySignalPlanesFrom(mid);
  EXPECT_FALSE(dst.HasAnyActiveForce());
  EXPECT_EQ(dst.ForcedSignalCount(), 0u);

  dst.CopySignalPlanesFrom(src_b);
  EXPECT_TRUE(dst.HasAnyActiveForce());
  EXPECT_FALSE(dst.IsForced(s0));
  EXPECT_TRUE(dst.IsForced(s1));
  EXPECT_EQ(dst.ForcedSignalCount(), 1u);
  EXPECT_EQ(dst.ReadEffective(s0)->ToU64().value_or(1u), 0u);
  EXPECT_EQ(dst.ReadEffective(s1)->ToU64().value_or(0u), 0xBBu);

  // SyncSignalPlanesFrom clearing forces from forced -> unforced must also invalidate bitmap.
  StateBuffer src_c = make_buf(4u);
  src_c.EnableDirtyTracking(true);
  ASSERT_TRUE(src_c.Deposit(s1, Logic4::FromU64(32u, 0x33u, false)).has_value());
  dst.SyncSignalPlanesFrom(src_c);
  EXPECT_FALSE(dst.HasAnyActiveForce());
  EXPECT_FALSE(dst.IsForced(s1));
  EXPECT_EQ(dst.ForcedSignalCount(), 0u);
  EXPECT_EQ(dst.ReadEffective(s1)->ToU64().value_or(0u), 0x33u);
}

// =============================================================================
// 13. Zero-Alloc Wide StateBuffer::DepositWithChange & DepositSliceWithChange
// =============================================================================

TEST(SvppSimPerfMemoryTest, WideStateBufferDepositAndSliceZeroAllocParity) {
  constexpr uint32_t kWidth = 300u;  // 10 words (> Logic4::kInlineWords and > 256 bits)
  StateBuffer buf;
  buf.EnableDirtyTracking(true);
  const SignalId s4 = buf.AddSignal(kWidth, false, true, Logic4::AllZ(kWidth, false));
  const SignalId s2 = buf.AddSignal(kWidth, false, false, Logic4::Zero(kWidth, false));
  ASSERT_TRUE(s4.IsValid());
  ASSERT_TRUE(s2.IsValid());
  buf.ResetDirtyTracking();

  // Golden bit reference for `s4`.
  std::vector<Bit4> golden(kWidth, Bit4::kZ);
  auto verify_bits = [&](SignalId id, const std::vector<Bit4>& exp) {
    const auto eff = buf.ReadEffective(id);
    ASSERT_TRUE(eff.has_value());
    ASSERT_EQ(eff->Width(), exp.size());
    for (uint32_t b = 0u; b < exp.size(); ++b) {
      EXPECT_EQ(eff->Bit(b), exp[b]) << "bit " << b;
    }
  };

  Logic4 prev_eff;
  Logic4 new_eff;

  // 1. Full-width wide DepositWithChange: change, then identical write returns false.
  Logic4 full_pat = Logic4::Zero(kWidth, false);
  for (uint32_t b = 0u; b < kWidth; ++b) {
    const Bit4 bit = (b % 7u == 0u) ? Bit4::kX
                     : (b % 5u == 0u) ? Bit4::kZ
                     : ((b & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
    full_pat.SetBit(b, bit);
    golden[b] = bit;
  }
  ASSERT_TRUE(buf.DepositWithChange(s4, full_pat, prev_eff, new_eff).value());
  EXPECT_EQ(prev_eff, Logic4::AllZ(kWidth, false));
  EXPECT_EQ(new_eff, full_pat);
  EXPECT_EQ(buf.DirtySignalCount(), 1u);
  verify_bits(s4, golden);

  buf.ResetDirtyTracking();
  EXPECT_FALSE(buf.DepositWithChange(s4, full_pat, prev_eff, new_eff).value());
  EXPECT_EQ(buf.DirtySignalCount(), 0u);

  // 2. Word-aligned 64-bit slice [95:32].
  Logic4 aligned_slice = Logic4::FromU64(64u, 0xA5A5'5A5A'1234'5678ULL, false);
  aligned_slice.SetBit(3u, Bit4::kX);
  aligned_slice.SetBit(61u, Bit4::kZ);
  const Logic4 before_aligned = *buf.ReadEffective(s4);
  for (uint32_t b = 0u; b < 64u; ++b) golden[32u + b] = aligned_slice.Bit(b);
  ASSERT_TRUE(buf.DepositSliceWithChange(s4, 32u, 64u, aligned_slice, prev_eff, new_eff).value());
  EXPECT_EQ(prev_eff, before_aligned);
  verify_bits(s4, golden);
  EXPECT_EQ(new_eff, *buf.ReadEffective(s4));
  EXPECT_FALSE(buf.DepositSliceWithChange(s4, 32u, 64u, aligned_slice, prev_eff, new_eff).value());

  // 3. Unaligned 41-bit slice [69:29] crossing 3 word boundaries + MSB slice [299:285].
  Logic4 unaligned_slice = Logic4::Zero(41u, false);
  for (uint32_t b = 0u; b < 41u; ++b) {
    const Bit4 bit = (b % 4u == 0u) ? Bit4::kOne
                     : (b % 4u == 1u) ? Bit4::kZero
                     : (b % 4u == 2u) ? Bit4::kX
                                      : Bit4::kZ;
    unaligned_slice.SetBit(b, bit);
    golden[29u + b] = bit;
  }
  ASSERT_TRUE(buf.DepositSliceWithChange(s4, 29u, 41u, unaligned_slice, prev_eff, new_eff).value());
  verify_bits(s4, golden);

  Logic4 top_slice = Logic4::FromU64(15u, 0x5A5Au, false);
  for (uint32_t b = 0u; b < 15u; ++b) golden[285u + b] = top_slice.Bit(b);
  ASSERT_TRUE(buf.DepositSliceWithChange(s4, 285u, 15u, top_slice, prev_eff, new_eff).value());
  verify_bits(s4, golden);

  // 4. Active partial unaligned force [55:40]: writing ONLY forced bits returns changed==false
  //    but updates driven plane and marks dirty; overlapping unforced bits returns changed==true.
  const Logic4 force_pat = Logic4::FromU64(16u, 0xCAFEu, false);
  ASSERT_TRUE(buf.ForceSlice(s4, 40u, 16u, force_pat).has_value());
  std::vector<Bit4> golden_eff = golden;
  for (uint32_t b = 0u; b < 16u; ++b) golden_eff[40u + b] = force_pat.Bit(b);
  verify_bits(s4, golden_eff);

  buf.ResetDirtyTracking();
  const Logic4 hidden_drv = Logic4::FromU64(16u, 0x1357u, false);
  EXPECT_FALSE(buf.DepositSliceWithChange(s4, 40u, 16u, hidden_drv, prev_eff, new_eff).value());
  EXPECT_EQ(buf.DirtySignalCount(), 1u);
  for (uint32_t b = 0u; b < 16u; ++b) golden[40u + b] = hidden_drv.Bit(b);
  verify_bits(s4, golden_eff);  // Effective bits unchanged while forced.

  // Write [63:36] overlapping forced [55:40] and unforced [39:36] + [63:56].
  const Logic4 overlap_drv = Logic4::FromU64(28u, 0x0ABC'DEFu, false);
  ASSERT_TRUE(buf.DepositSliceWithChange(s4, 36u, 28u, overlap_drv, prev_eff, new_eff).value());
  for (uint32_t b = 0u; b < 28u; ++b) {
    const uint32_t dst_b = 36u + b;
    golden[dst_b] = overlap_drv.Bit(b);
    if (dst_b < 40u || dst_b >= 56u) golden_eff[dst_b] = overlap_drv.Bit(b);
  }
  verify_bits(s4, golden_eff);
  EXPECT_EQ(new_eff, *buf.ReadEffective(s4));

  // Release partial force: underlying driven updates must surface bit-for-bit.
  ASSERT_TRUE(buf.ReleaseSlice(s4, 40u, 16u).has_value());
  verify_bits(s4, golden);

  // 5. Whole-signal force suppresses DepositWithChange effective change.
  ASSERT_TRUE(buf.Force(s4, Logic4::Zero(kWidth, false)).has_value());
  EXPECT_FALSE(buf.DepositWithChange(s4, Logic4::AllX(kWidth, false), prev_eff, new_eff).value());
  ASSERT_TRUE(buf.Release(s4).has_value());
  EXPECT_EQ(*buf.ReadEffective(s4), Logic4::AllX(kWidth, false));

  // 6. 2-state wide signal canonicalizes X/Z slice bits to 0.
  Logic4 xz_slice = Logic4::AllX(37u, false);
  xz_slice.SetBit(0u, Bit4::kOne);
  xz_slice.SetBit(36u, Bit4::kOne);
  ASSERT_TRUE(buf.DepositSliceWithChange(s2, 19u, 37u, xz_slice, prev_eff, new_eff).value());
  EXPECT_TRUE(new_eff.IsKnown());
  EXPECT_EQ(new_eff.Bit(19u), Bit4::kOne);
  EXPECT_EQ(new_eff.Bit(20u), Bit4::kZero);
  EXPECT_EQ(new_eff.Bit(55u), Bit4::kOne);
}

// =============================================================================
// 14. Lazy Per-Net GateSwitchEngine Allocation & Dynamic Activation
// =============================================================================

TEST(SvppSimPerfMemoryTest, GateSwitchLazyPerNetAllocationAndDynamicActivation) {
  std::string sv = "`timescale 1ns/1ns\nmodule top;\n";
  sv += "  wire pull_net;\n";
  sv += "  pullup (weak1) u_pu(pull_net);\n";
  for (int i = 0; i < 32; ++i) {
    sv += fmt::format("  logic [7:0] src_{0} = 8'h{1:02x};\n", i, (i * 5 + 3) & 0xFF);
    sv += fmt::format("  wire [7:0] plain_w_{0};\n", i);
    sv += fmt::format("  assign plain_w_{0} = src_{0};\n", i);
  }
  sv += "  initial begin\n";
  sv += "    #5  src_0 = 8'hAA;\n";
  sv += "    #10 src_0 = 8'h55;\n";
  sv += "    #10 $finish;\n";
  sv += "  end\n";
  sv += "endmodule\n";

  auto design = CompileString("gateswitch_lazy_alloc.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().message;
  ASSERT_GE(design->nets.size(), 33u);

  Kernel k(*design);
  // Before Run(), only the pullup target net should be allocated (not the 32 plain wires!).
  const size_t alloc_before = k.GateSwitchAllocatedNetCount();
  EXPECT_LE(alloc_before, 2u);
  EXPECT_LT(alloc_before, design->nets.size());

  ASSERT_TRUE(k.RunUntil(6u).has_value());
  EXPECT_EQ(k.GateSwitchAllocatedNetCount(), alloc_before);

  const auto w0_sid = design->FindSignal("top.plain_w_0");
  const auto pull_sid = design->FindSignal("top.pull_net");
  ASSERT_TRUE(w0_sid.has_value());
  ASSERT_TRUE(pull_sid.has_value());
  EXPECT_EQ(k.State().ReadEffective(*w0_sid)->ToU64().value_or(0u), 0xAAu);
  EXPECT_EQ(k.State().ReadEffective(*pull_sid)->Bit(0u), Bit4::kOne);
  // Strength query works on unallocated plain wire without forcing allocation.
  const auto s_plain = k.GetSignalBitStrength(*w0_sid, 1u);
  ASSERT_TRUE(s_plain.has_value());
  EXPECT_EQ(s_plain->val, Bit4::kOne);
  EXPECT_EQ(s_plain->s1, 6u);

  // Dynamically activate net delay on previously plain wire -> lazily allocates that net!
  svpp::ir::DelayTuple tup;
  tup.values.push_back(svpp::ir::DelayTriplet::Single(3.0));
  ASSERT_TRUE(k.PutGateSwitchNetDelay(*w0_sid, tup, 1.0, false));
  EXPECT_EQ(k.GateSwitchAllocatedNetCount(), alloc_before + 1u);

  // At t=15 src_0 changes to 0x55 with 3ns net delay -> still 0xAA at t=17, 0x55 at t=19.
  ASSERT_TRUE(k.RunUntil(17u).has_value());
  EXPECT_EQ(k.State().ReadEffective(*w0_sid)->ToU64().value_or(0u), 0xAAu);
  ASSERT_TRUE(k.RunUntil(19u).has_value());
  EXPECT_EQ(k.State().ReadEffective(*w0_sid)->ToU64().value_or(0u), 0x55u);
}

// =============================================================================
// 15. CommitNetDriverWrite Disjoint-Slice & Unchanged Fast Paths
// =============================================================================

TEST(SvppSimPerfMemoryTest, MultiDriverDisjointSliceAndUnchangedFastPaths) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic [7:0] s0 = 8'h11, s1 = 8'h22, s2 = 8'h33, s3 = 8'h44;
  logic [7:0] s4 = 8'h55, s5 = 8'h66, s6 = 8'h77, s7 = 8'h88;
  wire [63:0] bus;
  assign bus[7:0]   = s0;
  assign bus[15:8]  = s1;
  assign bus[23:16] = s2;
  assign bus[31:24] = s3;
  assign bus[39:32] = s4;
  assign bus[47:40] = s5;
  assign bus[55:48] = s6;
  assign bus[63:56] = s7;

  // Unaligned disjoint slices with an undriven gap [31:16] that must stay Z.
  logic [15:0] gap_lo = 16'hBEEF;
  logic [15:0] gap_hi = 16'hCAFE;
  wire [47:0] gap_bus;
  assign gap_bus[15:0]  = gap_lo;
  assign gap_bus[47:32] = gap_hi;

  // Overlapping multi-driver wire (must use ResolveTri, NOT disjoint fast path).
  logic [7:0] ov_a = 8'hF0;
  logic [7:0] ov_b = 8'hZZ;
  wire [7:0] ov_bus;
  assign ov_bus = ov_a;
  assign ov_bus = ov_b;

  // tri0 / tri1 nets (must resolve undriven Z -> 0 / 1, NOT disjoint fast path).
  logic [3:0] t0_drv = 4'hZ;
  logic [3:0] t1_drv = 4'hZ;
  tri0 [7:0] t0_bus;
  tri1 [7:0] t1_bus;
  assign t0_bus[3:0] = t0_drv;
  assign t0_bus[7:4] = 4'hA;
  assign t1_bus[3:0] = t1_drv;
  assign t1_bus[7:4] = 4'h5;

  logic [63:0] obs_bus_1, obs_bus_2;
  logic [47:0] obs_gap;
  logic [7:0] obs_ov_1, obs_ov_2, obs_t0, obs_t1;

  initial begin
    #5;
    obs_bus_1 = bus;
    obs_gap = gap_bus;
    obs_ov_1 = ov_bus;
    obs_t0 = t0_bus;
    obs_t1 = t1_bus;

    // Repeated unchanged writes + selective slice updates.
    for (int i = 0; i < 16; i++) begin
      #1;
      s0 = 8'h11;
      s3 = (i == 15) ? 8'hDE : 8'h44;
      s7 = (i == 15) ? 8'hAD : 8'h88;
    end
    ov_b = 8'h0F;
    #5;
    obs_bus_2 = bus;
    obs_ov_2 = ov_bus;
  end
endmodule
)sv";

  auto design = CompileString("net_disjoint_fastpath.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  auto run_mode = [&](BackendKind backend) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = (backend == BackendKind::kCpuParallel) ? 2u : 1u;
    opts.max_nonfail_assertion_events = 4096u;
    Kernel k(*design, opts);
    auto res = k.Run();
    auto rd = [&](std::string_view n) { return *k.State().ReadEffective(*design->FindSignal(n)); };
    return std::tuple{std::move(res), rd("top.obs_bus_1"), rd("top.obs_bus_2"), rd("top.obs_gap"),
                      rd("top.obs_ov_1"), rd("top.obs_ov_2"), rd("top.obs_t0"), rd("top.obs_t1")};
  };

  auto [sr, sb1, sb2, sgap, sov1, sov2, st0, st1] = run_mode(BackendKind::kCpuScalar);
  auto [pr, pb1, pb2, pgap, pov1, pov2, pt0, pt1] = run_mode(BackendKind::kCpuParallel);
  ASSERT_TRUE(sr.has_value()) << sr.error().message;
  ASSERT_TRUE(pr.has_value()) << pr.error().message;

  EXPECT_EQ(sb1.ToU64().value_or(0u), 0x8877665544332211ULL);
  EXPECT_EQ(sb2.ToU64().value_or(0u), 0xAD776655DE332211ULL);
  for (uint32_t b = 16u; b < 32u; ++b) EXPECT_EQ(sgap.Bit(b), Bit4::kZ) << "gap bit " << b;
  EXPECT_EQ(sgap.Resize(16u, false).ToU64().value_or(0u), 0xBEEFu);
  EXPECT_EQ(sgap.Shr(32u).Resize(16u, false).ToU64().value_or(0u), 0xCAFEu);
  EXPECT_EQ(sov1.ToU64().value_or(0u), 0xF0u);
  EXPECT_EQ(sov2, Logic4::AllX(8u, false));
  EXPECT_EQ(st0.ToU64().value_or(0u), 0xA0u);
  EXPECT_EQ(st1.ToU64().value_or(0u), 0x5Fu);

  EXPECT_EQ(sb1, pb1);
  EXPECT_EQ(sb2, pb2);
  EXPECT_EQ(sgap, pgap);
  EXPECT_EQ(sov1, pov1);
  EXPECT_EQ(sov2, pov2);
  EXPECT_EQ(st0, pt0);
  EXPECT_EQ(st1, pt1);

  // ExternalDeposit on a disjoint net invalidates fast-path sync; next driver write restores it.
  // Use t=3..4 (quiescent window before the loop at t=6..21 overwrites s0 back to 8'h11).
  Kernel k_ext(*design);
  ASSERT_TRUE(k_ext.RunUntil(3u).has_value());
  const auto bus_sid = design->FindSignal("top.bus");
  const auto s0_sid = design->FindSignal("top.s0");
  ASSERT_TRUE(bus_sid.has_value());
  ASSERT_TRUE(s0_sid.has_value());
  ASSERT_TRUE(k_ext.ExternalDeposit(*bus_sid, Logic4::Zero(64u, false)).has_value());
  EXPECT_EQ(k_ext.State().ReadEffective(*bus_sid)->ToU64().value_or(1u), 0u);
  ASSERT_TRUE(k_ext.ExternalDeposit(*s0_sid, Logic4::FromU64(8u, 0x99u, false)).has_value());
  ASSERT_TRUE(k_ext.RunUntil(4u).has_value());
  EXPECT_EQ(k_ext.State().ReadEffective(*bus_sid)->ToU64().value_or(0u), 0x8877665544332299ULL);

  // 2-driver `real` net soundness: Driver 0 writes 1.0, Driver 1 writes 2.0, then Driver 0
  // re-writes 1.0 (same per-driver value as before) — must NOT early-return and stay stuck at 2.0!
  constexpr std::string_view kRealNetSv = R"sv(
module top;
  wreal r_bus;
  logic r_sel = 1'b1;
  real r_d0 = 1.0;
  real r_d1 = 2.0;
  assign r_bus = r_sel ? r_d0 : 1.0;
  assign r_bus = r_d1;

  int obs_after_d1 = 0;
  int obs_after_d0_repeat = 0;

  initial begin
    #2;
    obs_after_d1 = (r_bus == 2.0);
    #2;
    r_sel = 1'b0;
    #2;
    obs_after_d0_repeat = (r_bus == 1.0);
  end
endmodule
)sv";
  auto real_design = CompileString("net_2drv_real.sv", std::string(kRealNetSv));
  ASSERT_TRUE(real_design.has_value()) << real_design.error().message;
  Kernel k_real(*real_design);
  auto r_real = k_real.Run();
  ASSERT_TRUE(r_real.has_value()) << r_real.error().message;
  EXPECT_EQ(
      k_real.State().ReadEffective(*real_design->FindSignal("top.obs_after_d1"))->ToU64().value_or(0),
      1u);
  EXPECT_EQ(k_real.State()
                .ReadEffective(*real_design->FindSignal("top.obs_after_d0_repeat"))
                ->ToU64()
                .value_or(0),
            1u);
}

// =============================================================================
// 16. PhaseHook::WantsAssertionEvents() Opt-Out & Counter/Failure Preservation
// =============================================================================

TEST(SvppSimPerfMemoryTest, PhaseHookWantsAssertionEventsSkipsCallbackPreservesCounters) {
  struct SilentAssertionHook final : PhaseHook {
    uint64_t calls = 0;
    [[nodiscard]] bool WantsAssertionEvents() const noexcept override { return false; }
    void OnAssertionEvent(const AssertionEvent&) override { ++calls; }
  };

  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 0;
  logic en = 1;
  logic ok = 1;
  int cyc = 0;

  always #5 clk = ~clk;

  always @(posedge clk) begin
    cyc <= cyc + 1;
    ok <= !((cyc == 50) || (cyc == 2000) || (cyc == 4200));
    assert (cyc != 77);
    assert #0 (cyc != 78);
    assert final (cyc != 79);
    if (cyc >= 4300) $finish;
  end

  p_chk: assert property (@(posedge clk) en |-> ok);
endmodule
)sv";

  auto design = CompileString("phasehook_wants_asserts.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  AssertionHookCounter verbose_hook;
  SilentAssertionHook silent_hook;
  EXPECT_TRUE(verbose_hook.WantsAssertionEvents());
  EXPECT_FALSE(silent_hook.WantsAssertionEvents());

  Kernel k_verbose(*design);
  k_verbose.SetPhaseHook(&verbose_hook);
  auto r_verbose = k_verbose.Run();
  ASSERT_TRUE(r_verbose.has_value()) << r_verbose.error().message;

  Kernel k_silent(*design);
  k_silent.SetPhaseHook(&silent_hook);
  auto r_silent = k_silent.Run();
  ASSERT_TRUE(r_silent.has_value()) << r_silent.error().message;

  EXPECT_EQ(silent_hook.calls, 0u);
  EXPECT_GT(verbose_hook.total_events, 16000u);
  EXPECT_EQ(verbose_hook.fail_events, 6u);  // 3 concurrent + 3 immediate/deferred fails.

  EXPECT_EQ(r_silent->assertions_passed, r_verbose->assertions_passed);
  EXPECT_EQ(r_silent->assertions_failed, r_verbose->assertions_failed);
  EXPECT_EQ(r_silent->assertions_failed, 6u);
  EXPECT_EQ(r_silent->assertion_events.size(), r_verbose->assertion_events.size());

  size_t silent_fails = 0u;
  for (const AssertionEvent& ev : r_silent->assertion_events) {
    if (ev.outcome == AssertionOutcome::kFail) ++silent_fails;
  }
  EXPECT_EQ(silent_fails, 6u);
}

// =============================================================================
// 17. O(1) Scope & Class Non-None HVL Member Lookup Parity
// =============================================================================

TEST(SvppSimPerfMemoryTest, O1ScopeAndClassMemberKindLookupParity) {
  std::string sv;
  sv += "interface sub_if;\n";
  sv += "  int q_items[$];\n";
  sv += "  event ev_done;\n";
  sv += "endinterface\n";
  sv += "interface bus_if;\n";
  sv += "  sub_if u_sub();\n";
  sv += "  int data_q[$];\n";
  sv += "endinterface\n";

  // Generate 32 distinct classes, including a base/derived pair with HVL containers.
  sv += "module top;\n";
  sv += "  class BaseItem;\n";
  sv += "    int payload_q[$];\n";
  sv += "    int tags[];\n";
  sv += "    int lut[string];\n";
  sv += "  endclass\n";
  for (int i = 0; i < 32; ++i) {
    sv += fmt::format("  class Decoy_{0};\n    int scalar_{0};\n    int q_{0}[$];\n  endclass\n",
                      i);
  }
  sv += "  class DerivedItem extends BaseItem;\n";
  sv += "    int extra_q[$];\n";
  sv += "  endclass\n";

  for (int i = 0; i < 16; ++i) {
    sv += fmt::format("  bus_if u_if_{0}();\n", i);
  }

  sv += R"sv(
  int ok_cls = 0;
  int ok_vif = 0;

  function automatic int check_vif(virtual bus_if vif);
    int v0, v1;
    vif.data_q.push_back(42);
    vif.u_sub.q_items.push_back(99);
    if (vif.data_q.size() != 1 || vif.u_sub.q_items.size() != 1) return 0;
    v0 = vif.data_q.pop_front();
    v1 = vif.u_sub.q_items.pop_front();
    return (v0 == 42 && v1 == 99 && vif.data_q.size() == 0 && vif.u_sub.q_items.size() == 0);
  endfunction

  initial begin
    automatic DerivedItem d0 = new();
    automatic BaseItem b = d0;
    automatic DerivedItem d;
    $cast(d, b);
    b.payload_q = '{10, 20, 30};
    b.tags = new[2];
    b.tags[0] = 7;
    b.tags[1] = 8;
    b.lut["k"] = 123;
    d.extra_q.push_back(55);
    ok_cls = (b.payload_q.size() == 3 && b.payload_q[2] == 30 &&
              b.tags[1] == 8 && b.lut["k"] == 123 && d.extra_q[0] == 55);
    ok_vif = check_vif(u_if_15);
  end
endmodule
)sv";

  auto design = CompileString("o1_scope_class_member_lookup.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.ok_cls"))->ToU64().value_or(0u), 1u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.ok_vif"))->ToU64().value_or(0u), 1u);
}

// =============================================================================
// 18. Static Read-Only `input` Container Clone Elision & Skip-Init Callee Locals
// =============================================================================

TEST(SvppSimPerfMemoryTest, ReadOnlyInputContainerCloneElisionAndZeroThrowawayAllocs) {
  constexpr std::string_view kSv = R"sv(
module top;
  class MiniPacker;
    bit m_bits[$];
    int total_bytes = 0;

    function void pack_bytes(input bit [7:0] data[]);
      for (int i = 0; i < data.size(); i++) begin
        total_bytes = total_bytes + data[i];
      end
      m_bits.push_back(data[0][0]);
    endfunction
  endclass

  bit [7:0] big_buf[];
  int q_in[$];
  int aa_in[int];

  int sum_da = 0;
  int sum_wrap = 0;
  int sum_q = 0;
  int sum_aa = 0;
  int packer_sum = 0;
  int packer_bits = 0;

  function automatic int checksum_da(input bit [7:0] data_buf[]);
    int acc = 0;
    for (int i = 0; i < data_buf.size(); i++) begin
      acc = acc + data_buf[i];
    end
    return acc;
  endfunction

  function automatic int checksum_wrapper(input bit [7:0] data_buf[]);
    return checksum_da(data_buf);
  endfunction

  function automatic int checksum_q(input int q[$]);
    int acc = 0;
    for (int i = 0; i < q.size(); i++) begin
      acc = acc + q[i];
    end
    return acc;
  endfunction

  function automatic int checksum_aa(input int aa[int]);
    int acc = 0;
    int k;
    if (aa.first(k)) begin
      do begin
        acc = acc + aa[k];
      end while (aa.next(k));
    end
    return acc;
  endfunction

  initial begin
    automatic MiniPacker p = new();
    big_buf = new[4096];
    for (int i = 0; i < 4096; i++) begin
      big_buf[i] = i[7:0];
    end
    q_in = '{3, 7, 11, 19};
    aa_in[1] = 100;
    aa_in[2] = 250;
    aa_in[3] = 50;

    for (int n = 0; n < 500; n++) begin
      sum_da = checksum_da(big_buf);
      sum_wrap = checksum_wrapper(big_buf);
      sum_q = checksum_q(q_in);
      sum_aa = checksum_aa(aa_in);
      p.pack_bytes(big_buf);
    end
    packer_sum = p.total_bytes;
    packer_bits = p.m_bits.size();
  end
endmodule
)sv";

  auto design = CompileString("ro_input_clone_elision.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  RunOptions opts;
  opts.enable_hvl_gc = false;                        // No GC: every leaked alloc stays visible.
  opts.max_mem_bytes_override = 256u * 1024u;        // 256 KiB cap (500x3x4KiB = 6 MiB if cloned!).

  Kernel k(*design, opts);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  // Sum of i[7:0] over i in 0..4095 = 16 * (255 * 256 / 2) = 522240.
  constexpr uint64_t kExpectedDa = 522240u;
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.sum_da"))->ToU64().value_or(0u),
            kExpectedDa);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.sum_wrap"))->ToU64().value_or(0u),
            kExpectedDa);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.sum_q"))->ToU64().value_or(0u), 40u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.sum_aa"))->ToU64().value_or(0u), 400u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.packer_sum"))->ToU64().value_or(0u),
            kExpectedDa * 500u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.packer_bits"))->ToU64().value_or(0u),
            500u);

  // Without GC, total live containers and estimated heap bytes must remain O(1), NOT O(500 calls)!
  const ProfileReport rep = k.CaptureProfileReport();
  EXPECT_LE(rep.dyn_array_count, 8u);
  EXPECT_LE(rep.queue_count, 8u);
  EXPECT_LE(rep.assoc_array_count, 8u);
  EXPECT_LT(k.Heap().EstimatedBytes(), 64u * 1024u);
  EXPECT_LT(k.Heap().AllocsSinceGc(), 64u);
}

// =============================================================================
// 19. Mutating, Aliasing, and Coercing `input` Containers Still Deep-Clone
// =============================================================================

TEST(SvppSimPerfMemoryTest, MutatingAliasingAndCoercingInputContainersStillDeepClone) {
  constexpr std::string_view kSv = R"sv(
module top;
  bit [7:0] g_buf[];
  bit [7:0] caller_da[];
  int caller_q[$];
  int caller_aa[string];
  logic [7:0] arr_4s[];
  int g_q[$];
  int q_escape_arr[2][$];
  int out_sink[4];

  typedef struct {
    int q[$];
  } box_t;

  class InnerMut;
    function new();
      g_q[0] = 777;
    endfunction
  endclass

  class OuterAutoInit;
    InnerMut inner = new();
  endclass

  class BufHolder;
    int mbuf[$];
  endclass

  class BufMutator;
    function int size();
      g_q[0] = 666;
      return 42;
    endfunction
  endclass

  class StaticCollision;
    static BufMutator mbuf;
  endclass

  int ok_da_elem = 0;
  int ok_da_new = 0;
  int ok_q = 0;
  int ok_aa = 0;
  int ok_global_alias = 0;
  int ok_ref_alias = 0;
  int ok_4s_to_2s = 0;
  int ok_arr_escape = 0;
  int ok_struct_elem_escape = 0;
  int ok_later_arg_mut = 0;
  int ok_out_lval_mut = 0;
  int ok_member_init_new = 0;
  int ok_field_collision = 0;

  function automatic int mutate_da_elem(input bit [7:0] data_buf[]);
    data_buf[0] = 8'hFF;
    return data_buf[0];
  endfunction

  function automatic int mutate_da_new(input bit [7:0] data_buf[]);
    data_buf = new[1];
    data_buf[0] = 8'hAA;
    return data_buf.size();
  endfunction

  function automatic int mutate_q(input int q[$]);
    q.push_back(999);
    void'(q.pop_front());
    return q.size();
  endfunction

  function automatic int mutate_aa(input int aa[string]);
    aa["k"] = 999;
    aa.delete("a");
    return aa.num();
  endfunction

  function automatic int read_while_mutating_global(input bit [7:0] data_buf[]);
    int before_v = data_buf[0];
    g_buf[0] = 8'hEE;
    return (before_v == 8'h11 && data_buf[0] == 8'h11) ? 1 : 0;
  endfunction

  function automatic int read_while_mutating_ref(input bit [7:0] a[], ref bit [7:0] b[]);
    int before_v = a[0];
    b[0] = 8'hDD;
    return (before_v == 8'h22 && a[0] == 8'h22) ? 1 : 0;
  endfunction

  function automatic int read_2s_from_4s(input bit [7:0] b2[]);
    return (b2[0] === 8'h00 && b2[1] === 8'h5A) ? 1 : 0;
  endfunction

  function automatic void store_into_fixed_arr(input int q[$]);
    q_escape_arr[0] = q;
  endfunction

  function automatic box_t get_box0(input box_t arr[]);
    return arr[0];
  endfunction

  function automatic int mut_g_q();
    g_q[0] = 555;
    return 1;
  endfunction

  function automatic int ro_read_first(input int q[$], input int tag);
    return q[0] + tag;
  endfunction

  function automatic void ro_copy_first(input int q[$], output int dst);
    dst = q[0];
  endfunction

  function automatic int ro_with_outer_new(input int q[$]);
    int before_v = q[0];
    OuterAutoInit o = new();
    return (before_v == 88 && q[0] == 88 && o != null) ? 1 : 0;
  endfunction

  function automatic int ro_with_colliding_size(input int q[$], input StaticCollision sc);
    int before_v = q[0];
    int sz = sc.mbuf.size();
    return (before_v == 55 && q[0] == 55 && sz == 42) ? 1 : 0;
  endfunction

  initial begin
    automatic box_t boxes[];
    automatic box_t got;
    automatic StaticCollision sc = new();
    automatic BufHolder bh = new();
    bh.mbuf.push_back(1);
    StaticCollision::mbuf = new();

    caller_da = '{8'h12, 8'h34};
    ok_da_elem = (mutate_da_elem(caller_da) == 8'hFF && caller_da[0] == 8'h12 &&
                  caller_da[1] == 8'h34);
    ok_da_new = (mutate_da_new(caller_da) == 1 && caller_da.size() == 2 && caller_da[0] == 8'h12);

    caller_q = '{10, 20, 30};
    ok_q = (mutate_q(caller_q) == 3 && caller_q.size() == 3 && caller_q[0] == 10 &&
            caller_q[2] == 30);

    caller_aa["a"] = 1;
    caller_aa["b"] = 2;
    ok_aa = (mutate_aa(caller_aa) == 2 && caller_aa.exists("a") && caller_aa["a"] == 1 &&
             !caller_aa.exists("k"));

    g_buf = '{8'h11, 8'h22};
    ok_global_alias = (read_while_mutating_global(g_buf) == 1 && g_buf[0] == 8'hEE);

    caller_da = '{8'h22, 8'h33};
    ok_ref_alias = (read_while_mutating_ref(caller_da, caller_da) == 1 && caller_da[0] == 8'hDD);

    arr_4s = new[2];
    arr_4s[0] = 8'hxx;
    arr_4s[1] = 8'h5A;
    ok_4s_to_2s = read_2s_from_4s(arr_4s);

    // 1a. Fixed-array (`ArrayLval`) escape must deep-clone input container.
    caller_q = '{10, 20};
    store_into_fixed_arr(caller_q);
    q_escape_arr[0].push_back(99);
    ok_arr_escape = (caller_q.size() == 2 && q_escape_arr[0].size() == 3);

    // 1b. Struct-array with embedded container (`box_t`) must deep-clone input container.
    boxes = new[1];
    boxes[0].q = '{7, 8};
    got = get_box0(boxes);
    got.q.push_back(99);
    ok_struct_elem_escape = (boxes[0].q.size() == 2 && got.q.size() == 3);

    // 2. Later arg / output-lval index mutating caller global must deep-clone earlier input arg.
    g_q = '{100, 200};
    ok_later_arg_mut = (ro_read_first(g_q, mut_g_q()) == 101 && g_q[0] == 555);
    g_q = '{300, 400};
    ro_copy_first(g_q, out_sink[mut_g_q()]);
    ok_out_lval_mut = (out_sink[1] == 300 && g_q[0] == 555);

    // 3. `Outer::new()` without explicit constructor still tracks `Inner inner = new()`.
    g_q = '{88, 89};
    ok_member_init_new = (ro_with_outer_new(g_q) == 1 && g_q[0] == 777);

    // 4. Static class field colliding with container field name (`mbuf`) must not misclassify.
    g_q = '{55, 56};
    ok_field_collision = (ro_with_colliding_size(g_q, sc) == 1 && g_q[0] == 666);
  end
endmodule
)sv";

  auto design = CompileString("mutating_aliasing_input_clone.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  auto check_ok = [&](std::string_view name) {
    const auto sid = design->FindSignal(name);
    ASSERT_TRUE(sid.has_value()) << name;
    EXPECT_EQ(k.State().ReadEffective(*sid)->ToU64().value_or(0u), 1u) << name;
  };
  check_ok("top.ok_da_elem");
  check_ok("top.ok_da_new");
  check_ok("top.ok_q");
  check_ok("top.ok_aa");
  check_ok("top.ok_global_alias");
  check_ok("top.ok_ref_alias");
  check_ok("top.ok_4s_to_2s");
  check_ok("top.ok_arr_escape");
  check_ok("top.ok_struct_elem_escape");
  check_ok("top.ok_later_arg_mut");
  check_ok("top.ok_out_lval_mut");
  check_ok("top.ok_member_init_new");
  check_ok("top.ok_field_collision");
}

// =============================================================================
// 20. Suspending & Forking Tasks Do NOT Elide Input Container Clones
// =============================================================================

TEST(SvppSimPerfMemoryTest, SuspendingAndForkingTasksPreserveInputContainerSnapshot) {
  constexpr std::string_view kSv = R"sv(
module top;
  int q_direct[$];
  int q_nested[$];
  int q_fork[$];
  int out_direct = 0;
  int out_nested = 0;
  int out_fork = 0;

  task automatic read_after_delay(input int q[$], output int res_v);
    #5;
    res_v = q[0];
  endtask

  task automatic delay_helper();
    #5;
  endtask

  task automatic read_via_helper(input int q[$], output int res_v);
    delay_helper();
    res_v = q[0];
  endtask

  task automatic spawn_reader(input int q[$]);
    fork
      begin
        #2;
        out_fork = q[0];
      end
    join_none
  endtask

  initial begin
    q_direct = '{42, 43};
    q_nested = '{77, 78};
    q_fork = '{123, 124};

    fork
      read_after_delay(q_direct, out_direct);
      read_via_helper(q_nested, out_nested);
      begin
        spawn_reader(q_fork);
        #1;
        q_direct[0] = 999;
        q_nested[0] = 888;
        q_fork[0] = 777;
      end
    join
    #5;
  end
endmodule
)sv";

  auto design = CompileString("suspending_forking_input_clone.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.out_direct"))->ToU64().value_or(0u),
            42u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.out_nested"))->ToU64().value_or(0u),
            77u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.out_fork"))->ToU64().value_or(0u),
            123u);
}

// =============================================================================
// 21. Defaulted / Omitted & `output` Container Parameter Slots Initialized Cleanly
// =============================================================================

TEST(SvppSimPerfMemoryTest, DefaultedAndOutputContainerParamSlotsInitializedCleanly) {
  constexpr std::string_view kSv = R"sv(
module top;
  int out_q[$];
  int ok_default = 0;
  int ok_output = 0;

  function automatic int sum_with_default(input int q[$] = '{10, 20, 30});
    int s = 0;
    for (int i = 0; i < q.size(); i++) s = s + q[i];
    return s;
  endfunction

  function automatic void fill_output_q(input int base, output int dst[$]);
    dst.push_back(base);
    dst.push_back(base + 1);
  endfunction

  initial begin
    automatic int custom_q[$] = '{5, 6};
    ok_default = (sum_with_default() == 60 && sum_with_default(custom_q) == 11);
    out_q = '{99, 98, 97};
    fill_output_q(40, out_q);
    ok_output = (out_q.size() == 2 && out_q[0] == 40 && out_q[1] == 41);
  end
endmodule
)sv";

  auto design = CompileString("default_output_container_params.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  Kernel k(*design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.ok_default"))->ToU64().value_or(0u),
            1u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.ok_output"))->ToU64().value_or(0u),
            1u);
}

// =============================================================================
// 22. GlsTimingEngine::IsTimedSignal & Timed Net Fast-Path Guard
// =============================================================================

TEST(SvppSimPerfMemoryTest, GlsIsTimedSignalAndTimedNetFastPathGuard) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ps
module buf_cell (input logic a, output wire y);
  assign y = a;
  specify
    (a => y) = (4, 4);
  endspecify
endmodule

module top;
  logic src = 0;
  logic [1:0] split_src = 2'b00;
  wire timed_out;
  wire untimed_w;
  wire [1:0] split_net;
  logic obs_before = 0;
  logic obs_after = 0;
  logic [1:0] split_before = 2'b00;
  logic [1:0] split_after = 2'b00;

  buf_cell u_buf (.a(src), .y(timed_out));
  assign untimed_w = src;
  assign split_net[0] = split_src[0];
  assign split_net[1] = split_src[1];

  initial begin
    #10;
    src = 1;
    split_src = 2'b11;
    #2;
    obs_before = timed_out;
    split_before = split_net;
    #4;
    obs_after = timed_out;
    split_after = split_net;
    #10;
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("gls_timed_net_guard.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  const auto buf_y = design->FindSignal("top.u_buf.y");
  const auto untimed_sig = design->FindSignal("top.untimed_w");
  const auto split_sig = design->FindSignal("top.split_net");
  ASSERT_TRUE(buf_y.has_value());
  ASSERT_TRUE(untimed_sig.has_value());
  ASSERT_TRUE(split_sig.has_value());

  Kernel k(*design);
  const auto* gls = k.GlsTiming();
  ASSERT_NE(gls, nullptr);
  EXPECT_TRUE(gls->IsTimedSignal(*buf_y));
  EXPECT_FALSE(gls->IsTimedSignal(*untimed_sig));
  EXPECT_FALSE(gls->IsTimedSignal(*split_sig));

  // Dynamically attach a 4ns port/interconnect delay onto the disjoint multi-driver `split_net`
  // and verify it immediately transitions to timed and never bypasses GLS scheduling.
  auto* mut_gls = k.MutableGlsTiming();
  ASSERT_NE(mut_gls, nullptr);
  mut_gls->PutSignalPortDelay(
      *split_sig, svpp::ir::DelayTuple{.values = {svpp::ir::DelayTriplet::Single(4.0)}}, 1000.0,
      false);
  EXPECT_TRUE(gls->IsTimedSignal(*split_sig));

  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.obs_before"))->ToU64().value_or(2u),
            0u);
  EXPECT_EQ(k.State().ReadEffective(*design->FindSignal("top.obs_after"))->ToU64().value_or(2u),
            1u);
  EXPECT_EQ(
      k.State().ReadEffective(*design->FindSignal("top.split_before"))->ToU64().value_or(9u), 0u);
  EXPECT_EQ(
      k.State().ReadEffective(*design->FindSignal("top.split_after"))->ToU64().value_or(9u), 3u);
  EXPECT_GE(k.GlsStats().path_delays_scheduled, 2u);
}

// =============================================================================
// 23. Configurable Non-Fail Assertion Event Cap & Sampled Clock Dedup Sync
// =============================================================================

TEST(SvppSimPerfMemoryTest, ConfigurableMaxNonFailAssertionEventsCapAndUnlimited) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 0;
  logic ok = 1;
  int cyc = 0;

  always #5 clk = ~clk;

  always @(posedge clk) begin
    cyc <= cyc + 1;
    ok <= !((cyc == 3) || (cyc == 12) || (cyc == 20));
    if (cyc >= 25) $finish;
  end

  p_cap: assert property (@(posedge clk) ok);
endmodule
)sv";

  auto design = CompileString("sva_configurable_cap.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  // 1. Small custom cap (5): only 5 non-fail events retained, all 3 fails kept, exact counters.
  {
    RunOptions opts;
    opts.max_nonfail_assertion_events = 5u;
    Kernel k(*design, opts);
    auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().message;
    EXPECT_GE(res->assertions_passed, 20u);
    EXPECT_EQ(res->assertions_failed, 3u);
    size_t nf = 0u;
    size_t fails = 0u;
    for (const AssertionEvent& ev : res->assertion_events) {
      if (ev.outcome == AssertionOutcome::kFail) {
        ++fails;
      } else {
        ++nf;
      }
    }
    EXPECT_EQ(nf, 5u);
    EXPECT_EQ(fails, 3u);
  }

  // 2. Unlimited (`0`): all pass and fail events retained.
  {
    RunOptions opts;
    opts.max_nonfail_assertion_events = 0u;
    Kernel k(*design, opts);
    auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().message;
    EXPECT_GE(res->assertions_passed, 20u);
    EXPECT_EQ(res->assertions_failed, 3u);
    size_t nf = 0u;
    size_t fails = 0u;
    for (const AssertionEvent& ev : res->assertion_events) {
      if (ev.outcome == AssertionOutcome::kFail) {
        ++fails;
      } else {
        ++nf;
      }
    }
    EXPECT_EQ(nf, res->assertions_passed);
    EXPECT_EQ(fails, 3u);
  }
}

TEST(SvppSimPerfMemoryTest, SampledClockDedupAcrossMultiEdgeDrainAndCheckpointRestore) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk_a = 0;
  logic clk_b = 0;
  logic [7:0] d_a = 8'd10;
  logic [7:0] d_b = 8'd100;
  logic [7:0] past_a = 8'd0;
  logic [7:0] past_b = 8'd0;
  int cyc = 0;

  always #5 begin
    clk_a = ~clk_a;
    clk_b = ~clk_b;
  end

  always @(posedge clk_a) begin
    cyc <= cyc + 1;
    d_a <= d_a + 8'd1;
    d_b <= d_b + 8'd2;
    past_a <= $past(d_a, 1, 1, @(posedge clk_a));
    past_b <= $past(d_b, 1, 1, @(posedge clk_b));
    if (cyc >= 12) $finish;
  end
endmodule
)sv";

  auto design = CompileString("sampled_clock_dedup_ckpt.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_sampled_clk_dedup_test";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);
  const auto ckpt_path = tmp_dir / "mid.ckpt";

  // Run uninterrupted baseline.
  uint64_t ref_pa = 0u;
  uint64_t ref_pb = 0u;
  {
    Kernel k_ref(*design);
    auto r = k_ref.Run();
    ASSERT_TRUE(r.has_value()) << r.error().message;
    ref_pa = k_ref.State().ReadEffective(*design->FindSignal("top.past_a"))->ToU64().value_or(0u);
    ref_pb = k_ref.State().ReadEffective(*design->FindSignal("top.past_b"))->ToU64().value_or(0u);
    EXPECT_GT(ref_pa, 10u);
    EXPECT_GT(ref_pb, 100u);
  }

  // Save checkpoint mid-run, restore into a fresh Kernel, and verify subsequent sampled clock
  // ticks continue to deduplicate and advance `$past` cleanly without stale mask bits.
  {
    Kernel k1(*design);
    ASSERT_TRUE(k1.RunUntil(30u).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());
  }
  {
    Kernel k2(*design);
    ASSERT_TRUE(k2.LoadCheckpoint(ckpt_path).has_value());
    auto r2 = k2.Run();
    ASSERT_TRUE(r2.has_value()) << r2.error().message;
    const uint64_t pa2 =
        k2.State().ReadEffective(*design->FindSignal("top.past_a"))->ToU64().value_or(0u);
    const uint64_t pb2 =
        k2.State().ReadEffective(*design->FindSignal("top.past_b"))->ToU64().value_or(0u);
    EXPECT_EQ(pa2, ref_pa);
    EXPECT_EQ(pb2, ref_pb);
  }

  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
}

// =============================================================================
// Wide (65..256-bit) 4-State Fastpath Classification, ALU & Process Parity
// =============================================================================

TEST(SvppSimPerfMemoryTest, FourStateWide256ClassificationAndDirectProcessEquivalence) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 1'b0;
  logic [31:0] narrow_in = 32'hA5A5_5A5A;
  logic [31:0] narrow_out;

  logic [64:0]  a65  = 65'h1_FFFF_FFFF_FFFF_FFFE;
  logic [64:0]  b65  = 65'h0_0000_0000_0000_0005;
  logic [64:0]  o65_arith, o65_bit, o65_mux;
  logic signed [64:0] sa65 = -65'sd10;
  logic signed [64:0] sb65 = 65'sd7;
  logic [5:0]   cmp65;

  logic [127:0] a128 = 128'h8000_0000_0000_0000_FFFF_FFFF_FFFF_FFFC;
  logic [127:0] b128 = 128'h0000_0000_0000_0001_0000_0000_0000_0009;
  logic [127:0] o128_mul, o128_sh, o128_cat, o128_rep;
  logic signed [127:0] sa128 = -128'sd1024;
  logic signed [127:0] sb128 = 128'sd256;
  logic signed [127:0] o128_ashr;
  logic [7:0]   idx128 = 8'd60;
  logic [15:0]  o128_dyn_plus, o128_dyn_minus;

  logic [191:0] a192 = 192'hDEAD_BEEF_CAFE_BABE_1234_5678_9ABC_DEF0_0123_4567_89AB_CDEF;
  logic [191:0] b192 = 192'h0000_0001_0000_0002_FFFF_FFFF_FFFF_FFFF_0000_0000_0000_0003;
  logic [191:0] o192_sub, o192_case;

  logic [255:0] a256 = 256'hFEDC_BA98_7654_3210_0123_4567_89AB_CDEF_AAAA_5555_FFFF_0000_1111_2222_3333_4444;
  logic [255:0] b256 = 256'h0123_4567_89AB_CDEF_FEDC_BA98_7654_3210_5555_AAAA_0000_FFFF_EEEE_DDDD_CCCC_BBBB;
  logic [255:0] o256_xor, o256_loop, o256_ff;
  logic [64:0]  o65_ff;
  logic [127:0] o128_ff;
  logic [191:0] o192_ff;
  logic         sel_xz = 1'bx;
  logic [5:0]   red256;
  logic [3:0]   eq256;
  logic [299:0] too_wide_in = 300'h1;
  logic [299:0] too_wide_out;

  // Narrow <=64b cone (must stay on four_state_narrow_cone_eligible).
  always_comb begin
    narrow_out = (narrow_in ^ 32'h0F0F_F0F0) + 32'd1;
  end

  // Too-wide >256b cone (must NOT be classified as wide256).
  always_comb begin
    too_wide_out = too_wide_in + 300'd1;
  end

  // 65-bit 4-state combinational cone: arithmetic, bitwise, signed/unsigned cmp, ternary X-merge.
  always_comb begin
    o65_arith = (a65 + b65) - (-b65);
    o65_bit = ((a65 & b65) | (a65 ^ b65)) ^ (~(a65 ~^ b65));
    o65_mux = sel_xz ? a65 : b65;
    cmp65 = {a65 < b65, a65 >= b65, sa65 < sb65, sa65 <= sb65, sa65 > sb65, sa65 >= sb65};
  end

  // 128-bit 4-state cone: multiply, shifts, signed >>>, concat, replicate, dynamic +:/-: slices.
  always_comb begin
    o128_mul = (a128[63:0] * b128[63:0]) + (a128 * 128'd3);
    o128_sh = (a128 << 5) ^ (b128 >> 3);
    o128_ashr = sa128 >>> 4;
    o128_cat = {a128[63:0], b128[127:64]};
    o128_rep = {4{a128[31:0]}};
    o128_dyn_plus = a128[idx128 +: 16];
    o128_dyn_minus = a128[idx128 -: 16];
  end

  // 192-bit 4-state cone: subtraction, casez, casts.
  always_comb begin
    o192_sub = a192 - b192;
    casez (a192[7:0])
      8'b11??_1111: o192_case = ~a192;
      default:      o192_case = a192 ^ b192;
    endcase
  end

  // 256-bit 4-state cone: reductions, equality/wild-eq, bounded for-loop lane XOR.
  always_comb begin
    o256_xor = (a256 ^ b256) | (a256 & ~b256);
    red256 = {&a256, ~&a256, |a256, ~|a256, ^a256, ~^a256};
    eq256 = {a256 == b256, a256 != b256, a256 === b256, a256 ==? b256};
    for (int lane = 0; lane < 4; lane = lane + 1) begin
      o256_loop[lane * 64 +: 64] = a256[lane * 64 +: 64] + b256[lane * 64 +: 64];
    end
  end

  // Multi-width 65..256-bit non-blocking FF pipeline.
  always_ff @(posedge clk) begin
    o65_ff  <= o65_arith ^ o65_mux;
    o128_ff <= o128_mul ^ o128_sh;
    o192_ff <= o192_sub ^ o192_case;
    o256_ff <= o256_xor ^ o256_loop;
  end

  initial begin
    #5 clk = 1'b1;
    #5 clk = 1'b0;
    a65 = 65'h1_xxxx_zzzz_1234_5678;
    a128 = 128'hzzzz_1234_xxxx_5678_9abc_def0_0000_0001;
    a256 = {4{64'hA5A5_xxxx_zzzz_5A5A}};
    sel_xz = 1'bz;
    idx128 = 8'd72;
    #5 clk = 1'b1;
    #5 clk = 1'b0;
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("wide256_fastpath.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const svpp::ir::PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 2u);
  ASSERT_EQ(plan.four_state_narrow_cone_eligible.size(), design->processes.size());
  ASSERT_EQ(plan.four_state_wide256_cone_eligible.size(), design->processes.size());

  size_t narrow_count = 0u;
  size_t wide256_count = 0u;
  for (size_t i = 0u; i < design->processes.size(); ++i) {
    // Mutually exclusive: a narrow <=64b cone must never flip to wide256.
    EXPECT_FALSE(plan.four_state_narrow_cone_eligible[i] &&
                 plan.four_state_wide256_cone_eligible[i])
        << "process " << i;
    if (plan.four_state_narrow_cone_eligible[i]) ++narrow_count;
    if (plan.four_state_wide256_cone_eligible[i]) ++wide256_count;
  }
  EXPECT_GE(narrow_count, 1u);   // narrow_out process stays on <=64b fastpath
  EXPECT_EQ(wide256_count, 5u);  // 65b, 128b, 192b, 256b comb + wide always_ff (not 300b)

  // Verify direct bit-exact equivalence between `TryEvalFourStateWide256FastPathProcess`
  // and the reference `EvalPureProcessIntoLog`/`EvalPureStmt` across known, X/Z, and forced states.
  auto make_state_with_stimulus = [&](bool inject_xz, bool inject_force) {
    StateBuffer st;
    for (const auto& s : design->signals) {
      const Logic4 init = s.init_val.Width() == s.width
                              ? s.init_val
                              : (s.four_state ? Logic4::AllX(s.width, s.is_signed)
                                              : Logic4::Zero(s.width, s.is_signed));
      (void)st.AddSignal(s.width, s.is_signed, s.four_state, init);
    }
    if (inject_xz) {
      (void)st.Deposit(*design->FindSignal("top.a65"),
                       *Logic4::ParseSvLiteral("65'h1_xxxx_00ff_zzzz_5a5a"));
      (void)st.Deposit(*design->FindSignal("top.b65"),
                       *Logic4::ParseSvLiteral("65'h1_00ff_00ff_1234_5a5a"));
      (void)st.Deposit(*design->FindSignal("top.a128"),
                       *Logic4::ParseSvLiteral("128'h8000_xxxx_1234_5678_zzzz_abcd_ef01_2345"));
      (void)st.Deposit(*design->FindSignal("top.b128"),
                       *Logic4::ParseSvLiteral("128'h0000_0001_0000_0002_0000_0003_0000_0004"));
      (void)st.Deposit(*design->FindSignal("top.a192"),
                       *Logic4::ParseSvLiteral(
                           "192'hdead_xxxx_cafe_babe_zzzz_5678_9abc_def0_1111_2222_3333_44ff"));
      (void)st.Deposit(*design->FindSignal("top.a256"),
                       *Logic4::ParseSvLiteral(
                           "256'hffff_xxxx_zzzz_0000_aaaa_5555_1234_5678_9abc_def0_0fed_cba9_8765_4321_0000_ffff"));
      (void)st.Deposit(*design->FindSignal("top.b256"),
                       *Logic4::ParseSvLiteral(
                           "256'hffff_xxxx_zzzz_0000_aaaa_5555_1234_5678_9abc_def0_0fed_cba9_8765_4321_0000_ffff"));
      (void)st.Deposit(*design->FindSignal("top.sel_xz"), *Logic4::ParseSvLiteral("1'bx"));
    }
    if (inject_force) {
      // Force across the 64-bit word boundary [60..71] on 128-bit and 256-bit inputs.
      (void)st.ForceSlice(*design->FindSignal("top.a128"), 60u, 12u,
                          *Logic4::ParseSvLiteral("12'hAx5"));
      (void)st.ForceSlice(*design->FindSignal("top.a256"), 124u, 8u,
                          *Logic4::ParseSvLiteral("8'h3z"));
    }
    return st;
  };

  for (int mode = 0; mode < 3; ++mode) {
    StateBuffer st = make_state_with_stimulus(/*inject_xz=*/mode >= 1, /*inject_force=*/mode == 2);
    const auto cert = st.BuildLayoutCertificate();
    ASSERT_TRUE(cert.has_value() && cert->valid);

    for (size_t i = 0u; i < design->processes.size(); ++i) {
      if (!plan.four_state_wide256_cone_eligible[i]) continue;
      const auto& proc = design->processes[i];
      const bool ff_mode = plan.parallel_ff_eligible[i];

      std::vector<Logic4> ref_locals;
      for (const auto& lm : design->ProcessLocals(proc)) ref_locals.push_back(lm.init_val);
      std::vector<Logic4> fast_locals = ref_locals;

      svpp::sim::detail::SimWriteLog ref_log;
      svpp::sim::detail::SimWriteLog fast_log;

      svpp::sim::detail::PureEvalCtx ref_ctx{
          .design = *design,
          .state = st,
          .locals = &ref_locals,
          .local_metas = &design->ProcessLocals(proc),
          .sig_map = design->ProcessSigTable(proc),
          .arr_map = design->ProcessArrTable(proc),
          .pid = proc.id,
          .scope = proc.scope,
          .ff_nba_mode = ff_mode,
          .log = ref_log,
      };
      if (ff_mode) {
        const auto& ew = std::get<svpp::ir::EventWaitIrStmt>(design->ProcessBody(proc)->node);
        svpp::sim::detail::EvalPureStmt(ref_ctx, *ew.body);
      } else {
        svpp::sim::detail::EvalPureProcessIntoLog(ref_ctx, proc);
      }

      svpp::sim::detail::PureEvalCtx fast_ctx{
          .design = *design,
          .state = st,
          .locals = &fast_locals,
          .local_metas = &design->ProcessLocals(proc),
          .sig_map = design->ProcessSigTable(proc),
          .arr_map = design->ProcessArrTable(proc),
          .pid = proc.id,
          .scope = proc.scope,
          .ff_nba_mode = ff_mode,
          .log = fast_log,
      };
      ASSERT_TRUE(svpp::sim::detail::TryEvalFourStateWide256FastPathProcess(fast_ctx, proc, *cert,
                                                                            true))
          << "mode=" << mode << " proc=" << i;
      EXPECT_EQ(fast_log.fastpath_evals, 1u);

      ASSERT_EQ(fast_log.direct_writes.size(), ref_log.direct_writes.size()) << "proc=" << i;
      for (size_t k = 0u; k < ref_log.direct_writes.size(); ++k) {
        EXPECT_EQ(fast_log.direct_writes[k].sig, ref_log.direct_writes[k].sig);
        EXPECT_EQ(fast_log.direct_writes[k].slice_lsb, ref_log.direct_writes[k].slice_lsb);
        EXPECT_EQ(fast_log.direct_writes[k].slice_width, ref_log.direct_writes[k].slice_width);
        EXPECT_EQ(fast_log.direct_writes[k].value, ref_log.direct_writes[k].value)
            << "mode=" << mode << " proc=" << i << " direct=" << k;
      }
      ASSERT_EQ(fast_log.nba_sig_writes.size(), ref_log.nba_sig_writes.size()) << "proc=" << i;
      for (size_t k = 0u; k < ref_log.nba_sig_writes.size(); ++k) {
        EXPECT_EQ(fast_log.nba_sig_writes[k].sig, ref_log.nba_sig_writes[k].sig);
        EXPECT_EQ(fast_log.nba_sig_writes[k].slice_lsb, ref_log.nba_sig_writes[k].slice_lsb);
        EXPECT_EQ(fast_log.nba_sig_writes[k].slice_width, ref_log.nba_sig_writes[k].slice_width);
        EXPECT_EQ(fast_log.nba_sig_writes[k].value, ref_log.nba_sig_writes[k].value)
            << "mode=" << mode << " proc=" << i << " nba=" << k;
      }
      EXPECT_EQ(fast_locals, ref_locals) << "mode=" << mode << " proc=" << i;
    }

    // Verify `DepositFast4_256WithChange` and `DepositSliceFast4_256WithChange` on wide signals.
    const SignalId s256 = *design->FindSignal("top.o256_ff");
    const Logic4 wval = *Logic4::ParseSvLiteral(
        "256'h1234_5678_9abc_def0_xxxx_zzzz_0000_ffff_aaaa_5555_1111_2222_3333_4444_5555_6666");
    Logic4 prev_e;
    Logic4 new_e;
    const auto fv = svpp::sim::detail::UnpackLogic4ToFast4_256(wval);
    ASSERT_TRUE(svpp::sim::detail::DepositFast4_256WithChange(st, s256, fv, prev_e, new_e).value());
    EXPECT_EQ(new_e, wval);
    EXPECT_EQ(svpp::sim::detail::PackFast4_256ToLogic4(
                  svpp::sim::detail::ReadUnforced256Unchecked(st, s256)),
              wval);
    const auto slice_v =
        svpp::sim::detail::UnpackLogic4ToFast4_256(*Logic4::ParseSvLiteral("16'h9z5x"));
    ASSERT_TRUE(svpp::sim::detail::DepositSliceFast4_256WithChange(st, s256, 120u, 16u, slice_v,
                                                                   prev_e, new_e)
                    .value());
    EXPECT_EQ(svpp::sim::detail::ExtractSlice(new_e, 120, 16u, false),
              *Logic4::ParseSvLiteral("16'h9z5x"));
  }

  // End-to-end scalar vs parallel Kernel::Run parity.
  auto run_kernel = [&](BackendKind backend, uint32_t threads) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = threads;
    Kernel k(*design, opts);
    auto r = k.Run();
    EXPECT_TRUE(r.has_value()) << (r.has_value() ? "" : r.error().Format());
    std::vector<Logic4> out;
    out.reserve(design->signals.size());
    for (size_t i = 0u; i < design->signals.size(); ++i) {
      out.push_back(k.State().ReadEffective(SignalId(static_cast<uint32_t>(i))).value());
    }
    return out;
  };
  const auto scalar_sigs = run_kernel(BackendKind::kCpuScalar, 1u);
  const auto parallel_sigs = run_kernel(BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(scalar_sigs, parallel_sigs);
}

// =============================================================================
// 24. Observer-Free Signal/Net Commit Fast Paths & Hook Parity
// =============================================================================

TEST(SvppSimPerfMemoryTest, CommitSignalWriteObserverFreeFastPathAndNetParity) {
  struct SigChangeRec {
    uint64_t time = 0;
    uint32_t sig_raw = 0;
    Logic4 value;
    bool operator==(const SigChangeRec&) const noexcept = default;
  };
  struct VcRecorderHook final : PhaseHook {
    std::vector<SigChangeRec> log;
    [[nodiscard]] bool WantsSignalChanges() const noexcept override { return true; }
    [[nodiscard]] bool MayMutateState() const noexcept override { return false; }
    [[nodiscard]] bool WantsDeltaEvents() const noexcept override { return false; }
    [[nodiscard]] bool WantsAssertionEvents() const noexcept override { return false; }
    void OnValueChange(uint64_t time, uint32_t /*delta*/, SignalId sig, const Logic4& value,
                       ProcessId /*driver*/) override {
      log.push_back(SigChangeRec{.time = time, .sig_raw = sig.raw, .value = value});
    }
  };

  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 0;
  logic rst_n = 0;
  logic [3:0] step = 0;
  logic [127:0] wide_q = 128'h0;
  logic [127:0] wide_comb;
  logic signed [31:0] s_reg = 32'sd0;
  logic [31:0] u_src = 32'h0;
  logic [127:0] fan_out;
  logic [7:0] pos_cnt = 0;
  logic [7:0] neg_cnt = 0;
  logic [31:0] forced_sig = 32'h10;
  logic [31:0] forced_obs;

  wire [127:0] disj_bus;
  logic signed [31:0] d_lo = 32'sd0;
  logic [31:0] d_mid = 32'h0;
  logic [63:0] d_hi = 64'h0;
  assign disj_bus[31:0] = d_lo;
  assign disj_bus[63:32] = d_mid;
  assign disj_bus[127:64] = d_hi;

  always #5 clk = ~clk;

  always_comb begin
    wide_comb = wide_q ^ {disj_bus[63:0], disj_bus[127:64]};
    fan_out = wide_comb + 128'h1;
    forced_obs = forced_sig + 32'h5;
  end

  always_ff @(posedge clk) begin
    pos_cnt <= pos_cnt + 8'd1;
    if (!rst_n) begin
      wide_q <= 128'h0123_4567_89AB_CDEF_FEDC_BA98_7654_3210;
      s_reg <= 32'sd7;
      d_lo <= 32'sd1;
      d_mid <= 32'h2;
      d_hi <= 64'h3;
    end else begin
      step <= step + 4'd1;
      // Alternating unchanged and changed wide/signed/disjoint-net writes.
      if (step[0]) begin
        wide_q <= wide_q ^ 128'h0001_0002_0003_0004_0005_0006_0007_0008;
        u_src <= u_src + 32'h11;
        s_reg <= $signed(u_src);
        d_lo <= d_lo - 32'sd3;
        d_mid <= d_mid + 32'h100;
        d_hi <= d_hi ^ 64'hA5A5_5A5A_1234_5678;
      end else begin
        wide_q <= wide_q;
        s_reg <= s_reg;
        d_lo <= d_lo;
        d_mid <= d_mid;
        d_hi <= d_hi;
      end
      forced_sig <= forced_sig + 32'h1;
    end
  end

  always_ff @(negedge clk) begin
    neg_cnt <= neg_cnt + 8'd1;
  end

  initial begin
    #3 force forced_sig = 32'hCAFE_0001;
    #9 rst_n = 1'b1;
    repeat (6) @(posedge clk);
    #1 release forced_sig;
    repeat (4) @(posedge clk);
    #1;
    $display("POS=%0d NEG=%0d S=%0d F=%08h FO=%08h W=%032h",
             pos_cnt, neg_cnt, s_reg, forced_sig, forced_obs, fan_out);
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("observer_free_fastpath.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto run_case = [&](BackendKind bk, uint32_t threads, VcRecorderHook* hook) {
    RunOptions opts;
    opts.backend = bk;
    opts.threads = threads;
    Kernel k(*design, opts);
    if (hook != nullptr) k.SetPhaseHook(hook);
    auto r = k.Run();
    EXPECT_TRUE(r.has_value()) << (r.has_value() ? "" : r.error().Format());
    std::vector<Logic4> sigs;
    sigs.reserve(design->signals.size());
    for (size_t i = 0u; i < design->signals.size(); ++i) {
      sigs.push_back(k.State().ReadEffective(SignalId(static_cast<uint32_t>(i))).value());
    }
    return std::pair{r.has_value() ? r->stdout_text : std::string{}, std::move(sigs)};
  };

  const auto [out_s_nohook, sigs_s_nohook] = run_case(BackendKind::kCpuScalar, 1u, nullptr);
  const auto [out_p_nohook, sigs_p_nohook] = run_case(BackendKind::kCpuParallel, 4u, nullptr);
  VcRecorderHook hook_s;
  VcRecorderHook hook_p;
  const auto [out_s_hook, sigs_s_hook] = run_case(BackendKind::kCpuScalar, 1u, &hook_s);
  const auto [out_p_hook, sigs_p_hook] = run_case(BackendKind::kCpuParallel, 4u, &hook_p);

  EXPECT_EQ(out_s_nohook, out_p_nohook);
  EXPECT_EQ(out_s_nohook, out_s_hook);
  EXPECT_EQ(out_s_hook, out_p_hook);
  EXPECT_EQ(sigs_s_nohook, sigs_p_nohook);
  EXPECT_EQ(sigs_s_nohook, sigs_s_hook);
  EXPECT_EQ(sigs_s_hook, sigs_p_hook);
  EXPECT_GT(hook_s.log.size(), 0u);
  EXPECT_EQ(hook_s.log, hook_p.log);
  EXPECT_EQ(sigs_s_nohook[design->FindSignal("top.pos_cnt")->Index()].ToU64().value_or(0u), 11u);
  EXPECT_EQ(sigs_s_nohook[design->FindSignal("top.neg_cnt")->Index()].ToU64().value_or(0u), 10u);
}

// =============================================================================
// 25. Comb Unchanged-Write Filter Under VC Hook & Delta-Bounded FF NBA Safety
// =============================================================================

TEST(SvppSimPerfMemoryTest, ParallelCombUnchangedFilterWithVcHookAndFfDeltaBoundedSafety) {
  // Part A: Comb unchanged-write filtering active under WantsSignalChanges() == true.
  struct SigTransition {
    uint64_t time = 0;
    uint32_t sig_raw = 0;
    Logic4 val;
    bool operator==(const SigTransition&) const noexcept = default;
  };
  struct VcHook final : PhaseHook {
    std::vector<SigTransition> events;
    [[nodiscard]] bool WantsSignalChanges() const noexcept override { return true; }
    [[nodiscard]] bool MayMutateState() const noexcept override { return false; }
    [[nodiscard]] bool WantsDeltaEvents() const noexcept override { return false; }
    [[nodiscard]] bool WantsAssertionEvents() const noexcept override { return false; }
    void OnValueChange(uint64_t time, uint32_t /*delta*/, SignalId sig, const Logic4& value,
                       ProcessId /*driver*/) override {
      events.push_back(SigTransition{.time = time, .sig_raw = sig.raw, .val = value});
    }
  };

  std::string comb_sv = R"sv(
module comb_unit (
  input  logic [31:0] a,
  input  logic        en,
  output logic [31:0] y_const,
  output logic [31:0] y_var,
  output logic [95:0] y_wide
);
  always_comb begin
    y_const = 32'hA5A5_5A5A;
    y_var   = en ? (a ^ 32'h1357_9BDF) : 32'h0000_0001;
    y_wide  = en ? {a, ~a, a + 32'h7} : 96'h1111_2222_3333_4444_5555_6666;
  end
endmodule

module top;
  logic [31:0] a = 32'h0;
  logic en = 1'b0;
  logic [3:0] x_src = 4'b10x1;
  bit [3:0] two_state_dst;
  always_comb two_state_dst = x_src;
)sv";
  for (int i = 0; i < 32; ++i) {
    comb_sv += fmt::format(
        "  logic [31:0] yc_{0}, yv_{0}; logic [95:0] yw_{0};\n"
        "  comb_unit u_{0} (.a(a + 32'd{0}), .en(en), .y_const(yc_{0}), .y_var(yv_{0}), "
        ".y_wide(yw_{0}));\n",
        i);
  }
  comb_sv += R"sv(
  initial begin
    #5 a = 32'h1;
    #5 a = 32'h2;
    #5 en = 1'b1; a = 32'h10;
    #5 a = 32'h10;
    #5 en = 1'b0; a = 32'h20;
    #5 x_src = 4'b1100;
    #5 $finish;
  end
endmodule
)sv";

  auto comb_design = CompileString("comb_vc_filter.sv", comb_sv);
  ASSERT_TRUE(comb_design.has_value()) << comb_design.error().Format();

  auto run_comb = [&](BackendKind bk, uint32_t threads) {
    RunOptions opts;
    opts.backend = bk;
    opts.threads = threads;
    opts.xprop.warn_two_state = true;
    VcHook hook;
    Kernel k(*comb_design, opts);
    k.SetPhaseHook(&hook);
    auto r = k.Run();
    EXPECT_TRUE(r.has_value()) << (r.has_value() ? "" : r.error().Format());
    return std::tuple{r.has_value() ? r->xprop_2state_losses : 0ull, std::move(hook.events)};
  };
  const auto [x2s_s, evs_s] = run_comb(BackendKind::kCpuScalar, 1u);
  const auto [x2s_p, evs_p] = run_comb(BackendKind::kCpuParallel, 4u);
  EXPECT_GT(x2s_s, 0u);
  EXPECT_EQ(x2s_s, x2s_p);
  EXPECT_GT(evs_s.size(), 0u);
  EXPECT_EQ(evs_s, evs_p);

  // Part B: Delta-bounded StepDelta(1) pause between Active and NBA + ExternalDeposit must not
  // drop a restoring `q <= old_val` NBA write.
  constexpr std::string_view kFfSv = R"sv(
module top;
  logic clk = 1'b0;
  logic [31:0] d = 32'h1111_2222;
  logic [31:0] q = 32'h1111_2222;
  always_ff @(posedge clk) begin
    q <= d;
  end
  initial begin
    #10 clk = 1'b1;
    #10 $finish;
  end
endmodule
)sv";
  auto ff_design = CompileString("ff_delta_bounded_nba.sv", std::string(kFfSv));
  ASSERT_TRUE(ff_design.has_value()) << ff_design.error().Format();
  const SignalId q_sig = *ff_design->FindSignal("top.q");
  const SignalId clk_sig = *ff_design->FindSignal("top.clk");

  for (BackendKind bk : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    RunOptions opts;
    opts.backend = bk;
    opts.threads = (bk == BackendKind::kCpuParallel) ? 4u : 1u;
    Kernel k(*ff_design, opts);
    // Step delta-by-delta until t=10 after `always_ff @(posedge clk)` has queued `q <= d`
    // in Active, right before the NBA region commits.
    bool injected = false;
    for (int step = 0; step < 32; ++step) {
      auto sr = k.StepDelta(1u);
      ASSERT_TRUE(sr.has_value()) << sr.error().Format();
      if (sr->end_time == 10u && k.State().ReadEffective(clk_sig)->ToU64().value_or(0u) == 1u) {
        // Advance one more delta so the posedge-triggered `always_ff` executes in Active.
        auto sr2 = k.StepDelta(1u);
        ASSERT_TRUE(sr2.has_value()) << sr2.error().Format();
        ASSERT_EQ(sr2->end_time, 10u);
        ASSERT_TRUE(k.ExternalDeposit(q_sig, Logic4::FromU64(32u, 0xDEAD'BEEFu, false)).has_value());
        ASSERT_EQ(k.State().ReadEffective(q_sig)->ToU64().value_or(0u), 0xDEAD'BEEFu);
        injected = true;
        break;
      }
    }
    ASSERT_TRUE(injected);
    auto fin = k.Run();
    ASSERT_TRUE(fin.has_value()) << fin.error().Format();
    EXPECT_EQ(k.State().ReadEffective(q_sig)->ToU64().value_or(0u), 0x1111'2222u)
        << "Restoring `q <= old_val` NBA must not be dropped during delta-bounded StepDelta";
  }
}

// =============================================================================
// 26. CommitArrayWrite & WriteArrayElem Fast Paths, Forces, Lazy Init & Hooks
// =============================================================================

TEST(SvppSimPerfMemoryTest, CommitArrayWriteAndWriteArrayElemFastPathParity) {
  struct ArrChangeRec {
    uint64_t time = 0;
    uint32_t arr_raw = 0;
    uint32_t idx = 0;
    Logic4 val;
    bool operator==(const ArrChangeRec&) const noexcept = default;
  };
  struct ArrHook final : PhaseHook {
    std::vector<ArrChangeRec> events;
    [[nodiscard]] bool WantsSignalChanges() const noexcept override { return true; }
    [[nodiscard]] bool MayMutateState() const noexcept override { return false; }
    [[nodiscard]] bool WantsDeltaEvents() const noexcept override { return false; }
    [[nodiscard]] bool WantsAssertionEvents() const noexcept override { return false; }
    void OnArrayValueChange(uint64_t time, uint32_t /*delta*/, svpp::ArrayId arr,
                            uint32_t linear_idx, const Logic4& value,
                            ProcessId /*driver*/) override {
      events.push_back(
          ArrChangeRec{.time = time, .arr_raw = arr.raw, .idx = linear_idx, .val = value});
    }
  };

  constexpr std::string_view kSv = R"sv(
module top;
  logic [31:0] mem [0:7];
  logic signed [15:0] smem [0:3];
  logic [95:0] wide_mem [0:3];
  bit   [31:0] bmem [0:3];
  logic [31:0] lazy_mem [0:2047];
  logic [31:0] obs = 32'h0;
  int obs_wakes = 0;

  always @(*) begin
    obs = mem[0] ^ mem[1] ^ {16'h0, smem[0]} ^ wide_mem[0][31:0] ^ bmem[0] ^ lazy_mem[512];
    obs_wakes = obs_wakes + 1;
  end

  initial begin
    // Matching init writes on lazy_mem (under initreg=0 or initreg=1 tested below).
    #2 lazy_mem[512] = 32'h0000_0000;
    #2 lazy_mem[512] = 32'hFFFF_FFFF;
    #2 lazy_mem[512] = 32'h1234_5678;
    #2 lazy_mem[512] = 32'h1234_5678;  // unchanged write
    #2 mem[0] = 32'hAAAA_BBBB;
    #2 mem[0] = 32'hAAAA_BBBB;         // unchanged full write
    #2 mem[0][15:8] = 8'hBB;           // unchanged partial-slice write
    #2 mem[0][15:8] = 8'h55;           // changed partial-slice write
    #2 mem[1] = 32'h1122_3344;
    #2 smem[0] = 16'hFFFF;             // signedness mismatch exact-width write
    #2 smem[0] = -16'sd1;              // unchanged write
    #2 wide_mem[0] = 96'h0123_4567_89AB_CDEF_55AA_33CC;
    #2 wide_mem[0] = 96'h0123_4567_89AB_CDEF_55AA_33CC;  // unchanged wide write
    #2 bmem[0] = 32'h0000_00FF;
    #2 bmem[0] = 32'h0000_00FF;        // unchanged 2-state write
    #2 bmem[0] = 32'hxxxx_0000;        // 2-state X coercion to 0
    #2 $finish;
  end
endmodule
)sv";

  auto design = CompileString("array_write_fastpath.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const svpp::ArrayId mem_arr = *design->FindArray("top.mem");
  const svpp::ArrayId lazy_arr = *design->FindArray("top.lazy_mem");
  const SignalId obs_sig = *design->FindSignal("top.obs");
  const SignalId wakes_sig = *design->FindSignal("top.obs_wakes");

  for (svpp::sim::InitRegMode irm : {svpp::sim::InitRegMode::kZero, svpp::sim::InitRegMode::kOne}) {
    auto run_arr = [&](BackendKind bk, uint32_t threads, ArrHook* hook) {
      RunOptions opts;
      opts.backend = bk;
      opts.threads = threads;
      opts.initreg.mode = irm;
      opts.initreg.mode_explicit = true;
      Kernel k(*design, opts);
      if (hook != nullptr) k.SetPhaseHook(hook);
      auto r = k.Run();
      EXPECT_TRUE(r.has_value()) << (r.has_value() ? "" : r.error().Format());
      return std::tuple{
          k.State().ReadEffective(obs_sig).value(),
          k.State().ReadEffective(wakes_sig).value(),
          k.State().ReadArrayElem(mem_arr, 0u).value(),
          k.State().ReadArrayElem(lazy_arr, 512u).value(),
      };
    };

    const auto res_s_nh = run_arr(BackendKind::kCpuScalar, 1u, nullptr);
    const auto res_p_nh = run_arr(BackendKind::kCpuParallel, 4u, nullptr);
    ArrHook hook_s;
    ArrHook hook_p;
    const auto res_s_h = run_arr(BackendKind::kCpuScalar, 1u, &hook_s);
    const auto res_p_h = run_arr(BackendKind::kCpuParallel, 4u, &hook_p);

    EXPECT_EQ(res_s_nh, res_p_nh);
    EXPECT_EQ(res_s_nh, res_s_h);
    EXPECT_EQ(res_s_h, res_p_h);
    EXPECT_EQ(hook_s.events, hook_p.events);
    EXPECT_EQ(std::get<2>(res_s_nh).ToU64().value_or(0u), 0xAAAA'55BBu);
    EXPECT_EQ(std::get<3>(res_s_nh).ToU64().value_or(0u), 0x1234'5678u);

    // Count lazy_mem[512] callbacks: initreg=0 skips t=2 (0->0), initreg=1 fires at t=2 (all1->0).
    size_t lazy_cbs = 0u;
    for (const auto& ev : hook_s.events) {
      if (ev.arr_raw == lazy_arr.raw && ev.idx == 512u) ++lazy_cbs;
    }
    EXPECT_EQ(lazy_cbs, (irm == svpp::sim::InitRegMode::kZero) ? 2u : 3u);
  }

  // Forced array element: writes while forced must not emit callbacks; release restores driven.
  constexpr std::string_view kForceArrSv = R"sv(
module top;
  logic [31:0] arr [0:3];
  initial begin
    #2 arr[1] = 32'h1111_1111;
    #6 arr[1] = 32'h2222_2222;
    #4 arr[1][7:0] = 8'h99;
    #8 $finish;
  end
endmodule
)sv";
  auto fdesign = CompileString("force_array_write.sv", std::string(kForceArrSv));
  ASSERT_TRUE(fdesign.has_value()) << fdesign.error().Format();
  const svpp::ArrayId farr = *fdesign->FindArray("top.arr");

  ArrHook fhook;
  Kernel fk(*fdesign);
  fk.SetPhaseHook(&fhook);
  // Step past t=2 write, force arr[1]=0xCCCC_CCCC at t=4, let t=8 and t=12 writes run under force,
  // then release at t=14.
  ASSERT_TRUE(fk.RunUntil(4u).has_value());
  ASSERT_EQ(fk.State().ReadArrayElem(farr, 1u)->ToU64().value_or(0u), 0x1111'1111u);
  ASSERT_TRUE(fk.ExternalForceArrayElem(farr, 1u, Logic4::FromU64(32u, 0xCCCC'CCCCu, false)).has_value());
  const size_t cbs_after_force = fhook.events.size();
  ASSERT_TRUE(fk.RunUntil(14u).has_value());
  // Writes at t=8 and t=12 happened while forced: zero new OnArrayValueChange callbacks!
  EXPECT_EQ(fhook.events.size(), cbs_after_force);
  EXPECT_EQ(fk.State().ReadArrayElem(farr, 1u)->ToU64().value_or(0u), 0xCCCC'CCCCu);
  ASSERT_TRUE(fk.ExternalReleaseArrayElem(farr, 1u).has_value());
  // Release restores underlying driven value updated by t=8 full write + t=12 slice write.
  EXPECT_EQ(fk.State().ReadArrayElem(farr, 1u)->ToU64().value_or(0u), 0x2222'2299u);
  EXPECT_EQ(fhook.events.size(), cbs_after_force + 1u);
  ASSERT_TRUE(fk.Run().has_value());
}

TEST(SvppSimPerfMemoryTest, MutatingPhaseHookMidCombWavePreservesUnchangedWrite) {
  // Custom PhaseHook inherits default `MayMutateState() == true`. When `a` changes in a
  // combinational wave, it synchronously mutates `b` via `ExternalDeposit(b, 1)` before the
  // higher-PID `always_comb b = x & y;` commits its unchanged write `0`. Comb unchanged-write
  // filtering must stay disabled so `b` is restored to `0` identically in scalar and parallel.
  struct MidCombMutatingHook final : PhaseHook {
    Kernel* kernel = nullptr;
    SignalId a_sig = SignalId::Invalid();
    SignalId b_sig = SignalId::Invalid();
    uint32_t mutations = 0u;
    [[nodiscard]] bool WantsSignalChanges() const noexcept override { return true; }
    [[nodiscard]] bool WantsDeltaEvents() const noexcept override { return false; }
    [[nodiscard]] bool WantsAssertionEvents() const noexcept override { return false; }
    void OnValueChange(uint64_t time, uint32_t /*delta*/, SignalId sig, const Logic4& value,
                       ProcessId /*driver*/) override {
      if (time == 10u && sig == a_sig && value.ToU64().value_or(0u) == 1u && mutations == 0u) {
        ++mutations;
        EXPECT_TRUE(kernel->ExternalDeposit(b_sig, Logic4::FromU64(1u, 1u, false)).has_value());
      }
    }
  };

  std::string sv = R"sv(
module heavy_comb_pad (
  input  logic [31:0] in_v,
  output logic [31:0] out_v
);
  always_comb begin
    logic [31:0] acc;
    acc = in_v;
    for (int k = 0; k < 16; k++) acc = (acc << 1) ^ (acc >> 3) ^ 32'(k * 13 + 7);
    out_v = acc;
  end
endmodule

module top;
  logic x = 1'b0;
  logic y = 1'b0;
  logic a = 1'b0;
  logic b = 1'b0;
  logic [31:0] pad_in = 32'h0;
  always_comb a = x;
)sv";
  // Pad enough parallel comb work so `kCpuParallel` exceeds `kParallelCostCutoff` and runs
  // multi-threaded comb evaluation with `b = x & y` at a higher ProcessId than `a = x`.
  for (int i = 0; i < 16; ++i) {
    sv += fmt::format(
        "  logic [31:0] pad_out_{0};\n"
        "  heavy_comb_pad u_pad_{0} (.in_v(pad_in + 32'd{0}), .out_v(pad_out_{0}));\n",
        i);
  }
  sv += R"sv(
  always_comb b = x & y;

  initial begin
    #10 begin
      x = 1'b1;
      pad_in = 32'h1234_5678;
    end
    #10 $finish;
  end
endmodule
)sv";

  auto design = CompileString("mutating_hook_mid_comb.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const SignalId a_sig = *design->FindSignal("top.a");
  const SignalId b_sig = *design->FindSignal("top.b");

  for (BackendKind bk : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    RunOptions opts;
    opts.backend = bk;
    opts.threads = (bk == BackendKind::kCpuParallel) ? 4u : 1u;
    Kernel k(*design, opts);
    MidCombMutatingHook hook;
    hook.kernel = &k;
    hook.a_sig = a_sig;
    hook.b_sig = b_sig;
    EXPECT_TRUE(hook.MayMutateState());
    k.SetPhaseHook(&hook);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(hook.mutations, 1u);
    EXPECT_EQ(k.State().ReadEffective(a_sig)->ToU64().value_or(99u), 1u);
    EXPECT_EQ(k.State().ReadEffective(b_sig)->ToU64().value_or(99u), 0u)
        << "Higher-PID unchanged comb write `b = x & y` must overwrite mid-wave ExternalDeposit";
  }
}

}  // namespace
