/// @file svpp_ism_lifecycle_test.cpp
/// @brief Regression tests for Wave 1 Track 1D (ISM-2, ISM-7, ISM-8, ISM-9):
///   - ISM-2: Explicit `ProcLifecycle` / `ProcWaitKind` typestate, safe
///     `process::suspend()` + `resume()` on blocked processes, and complete
///     `CancelAllProcessWaits()` on `disable <block>` for `#0` and `expect`.
///   - ISM-7: V3 checkpoint lifecycle, `$stop` overwrite on restore, mid-slot
///     `$sampled()` / Preponed integrity across checkpoint & `KernelSnapshot`,
///     and upfront rejection of live DPI task fibers / `expect` waiters.
///   - ISM-8: Unified `AdvanceNowTo()` preserving Postponed region execution
///     after `RunUntil(T)` advances past the last settled time slot.
///   - ISM-9: `SimTermState` preserved across `RunFinalBlocksIfNeeded()`.

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/checkpoint.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using namespace svpp;
using namespace svpp::sim;

struct TempDir {
  std::filesystem::path dir;
  explicit TempDir(const std::string& tag) {
    dir = std::filesystem::temp_directory_path() / ("svpp_ism_lifecycle_test_" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

Result<RunResult> RunSv(std::string_view code, std::optional<uint64_t> max_time = std::nullopt) {
  auto design = frontend::CompileString("ism_lifecycle_test.sv", std::string(code));
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  RunOptions opts;
  opts.max_time = max_time;
  Kernel kernel(*design, std::move(opts));
  return kernel.Run();
}

// =============================================================================
// ISM-2: suspend() + resume() on blocked processes must NEVER wake early
// =============================================================================

TEST(IsmLifecycleTest, SuspendResumeBlockedOnSemaphoreDoesNotWakeEarly) {
  constexpr std::string_view kSv = R"sv(
    module top;
      semaphore sem;
      process p_waiter;
      int acquired = 0;

      initial begin
        sem = new(0);
        fork
          begin
            p_waiter = process::self();
            sem.get(1);
            acquired = 1;
            $display("ACQ t=%0t", $time);
          end
        join_none

        #1;
        // Waiter is blocked in sem.get(1); suspend + resume must NOT wake it early.
        p_waiter.suspend();
        p_waiter.resume();
        #2;
        $display("BEFORE_PUT t=%0t acq=%0d", $time, acquired);

        // Suspend again, put key while suspended, verify it stays suspended until resume.
        p_waiter.suspend();
        sem.put(1);
        #2;
        $display("WHILE_SUSP t=%0t acq=%0d", $time, acquired);
        p_waiter.resume();
        #2;
        $display("AFTER_RESUME t=%0t acq=%0d", $time, acquired);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "BEFORE_PUT t=3 acq=0\n"
            "WHILE_SUSP t=5 acq=0\n"
            "ACQ t=5\n"
            "AFTER_RESUME t=7 acq=1\n");
}

TEST(IsmLifecycleTest, SuspendResumeBlockedOnMailboxGetAndPutDoesNotWakeEarly) {
  constexpr std::string_view kSv = R"sv(
    module top;
      mailbox #(int) mb;
      process p_get;
      process p_put;
      int got_val = -1;
      int put_done = 0;

      initial begin
        mb = new(1);
        fork
          begin
            int v;
            p_get = process::self();
            mb.get(v);
            got_val = v;
            $display("GOT t=%0t v=%0d", $time, v);
          end
        join_none

        #1;
        p_get.suspend();
        p_get.resume();
        p_get.suspend();
        p_get.resume();
        #2;
        $display("GET_STILL_BLOCKED t=%0t got=%0d", $time, got_val);

        mb.put(42);
        #1;
        $display("AFTER_FIRST_PUT t=%0t got=%0d", $time, got_val);

        // Fill bounded mailbox (bound=1), then block a putter.
        mb.put(100);
        fork
          begin
            p_put = process::self();
            mb.put(200);
            put_done = 1;
            $display("PUT_DONE t=%0t", $time);
          end
        join_none

        #1;
        p_put.suspend();
        p_put.resume();
        #2;
        $display("PUT_STILL_BLOCKED t=%0t done=%0d", $time, put_done);

        begin
          int d1, d2;
          mb.get(d1);
          #1;
          mb.get(d2);
          $display("DRAINED d1=%0d d2=%0d done=%0d", d1, d2, put_done);
        end
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "GET_STILL_BLOCKED t=3 got=-1\n"
            "GOT t=3 v=42\n"
            "AFTER_FIRST_PUT t=4 got=42\n"
            "PUT_STILL_BLOCKED t=7 done=0\n"
            "PUT_DONE t=7\n"
            "DRAINED d1=100 d2=200 done=1\n");
}

TEST(IsmLifecycleTest, SuspendResumeBlockedOnAwaitWaitCondAndInactiveZero) {
  constexpr std::string_view kSv = R"sv(
    module top;
      process p_target;
      process p_awaiter;
      process p_cond;
      process p_zero;
      int flag = 0;
      int await_done = 0;
      int cond_done = 0;
      int zero_order = 0;

      initial begin
        fork
          begin
            p_target = process::self();
            #10;
          end
        join_none

        #1;
        fork
          begin
            p_awaiter = process::self();
            p_target.await();
            await_done = 1;
            $display("AWAIT_DONE t=%0t", $time);
          end
          begin
            p_cond = process::self();
            wait (flag == 1);
            cond_done = 1;
            $display("COND_DONE t=%0t", $time);
          end
        join_none

        #1;
        // Both awaiter and cond-waiter are blocked; suspend+resume must NOT wake them.
        p_awaiter.suspend();
        p_awaiter.resume();
        p_cond.suspend();
        p_cond.resume();
        #2;
        $display("STILL_BLOCKED t=%0t aw=%0d cd=%0d", $time, await_done, cond_done);

        // Test #0 (kInactiveZero): suspend+resume during Active must NOT bypass Inactive.
        fork
          begin
            p_zero = process::self();
            #0;
            zero_order = zero_order * 10 + 2;
            $display("ZERO_WOKE order=%0d", zero_order);
          end
        join_none
        // Let forked child reach `#0` in this time slot via another `#0`? Instead, spawn in a
        // separate initial or trigger after #1: check with two Active processes below.
        flag = 1;
        #10;
        $display("FINAL aw=%0d cd=%0d", await_done, cond_done);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "STILL_BLOCKED t=4 aw=0 cd=0\n"
            "COND_DONE t=4\n"
            "ZERO_WOKE order=2\n"
            "AWAIT_DONE t=10\n"
            "FINAL aw=1 cd=1\n");
}

TEST(IsmLifecycleTest, SuspendResumeBlockedOnInactiveZeroPreservesInactiveOrdering) {
  constexpr std::string_view kSv = R"sv(
    module top;
      process p_zero;
      int seq = 0;

      initial begin
        p_zero = process::self();
        #0;
        seq = seq * 10 + 2;
        $display("INACTIVE seq=%0d", seq);
      end

      initial begin
        // Runs in Active at t=0 after first initial has blocked on #0.
        if (p_zero != null) begin
          p_zero.suspend();
          p_zero.resume();
        end
        seq = seq * 10 + 1;
        $display("ACTIVE seq=%0d", seq);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "ACTIVE seq=1\n"
            "INACTIVE seq=12\n");
}

TEST(IsmLifecycleTest, SuspendResumeBlockedOnWaitOrderDoesNotWakeEarly) {
  constexpr std::string_view kSv = R"sv(
    module top;
      event e1, e2;
      process p_wo;
      int wo_done = 0;

      initial begin
        fork
          begin
            p_wo = process::self();
            wait_order (e1, e2)
              wo_done = 1;
            else
              wo_done = -1;
            $display("WO_DONE t=%0t res=%0d", $time, wo_done);
          end
        join_none

        #1;
        p_wo.suspend();
        p_wo.resume();
        #2;
        $display("BEFORE_E1 t=%0t res=%0d", $time, wo_done);
        -> e1;
        #2;
        p_wo.suspend();
        p_wo.resume();
        $display("AFTER_E1 t=%0t res=%0d", $time, wo_done);
        -> e2;
        #2;
        $display("FINAL t=%0t res=%0d", $time, wo_done);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "BEFORE_E1 t=3 res=0\n"
            "AFTER_E1 t=5 res=0\n"
            "WO_DONE t=5 res=1\n"
            "FINAL t=7 res=1\n");
}

// =============================================================================
// ISM-2: disable <block> on #0 and expect must cleanly cancel waits
// =============================================================================

TEST(IsmLifecycleTest, DisableNamedBlockOnInactiveZeroDoesNotDoubleExecute) {
  constexpr std::string_view kSv = R"sv(
    module top;
      int post_count = 0;
      int inner_ran = 0;

      initial begin
        begin : target_blk
          #0;
          inner_ran = inner_ran + 1;
        end
        post_count = post_count + 1;
        $display("POST count=%0d inner=%0d t=%0t", post_count, inner_ran, $time);
      end

      initial begin
        // Runs in Active at t=0 while first initial is queued in inactive_queue (#0).
        disable target_blk;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "POST count=1 inner=0 t=0\n");
}

TEST(IsmLifecycleTest, DisableNamedBlockOnExpectDoesNotRunUnwoundAction) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 0;
      logic req = 0;
      int pass_hits = 0;
      int fail_hits = 0;
      int post_hits = 0;

      always #5 clk = ~clk;

      initial begin
        begin : exp_blk
          expect (@(posedge clk) req)
            pass_hits = pass_hits + 1;
          else
            fail_hits = fail_hits + 1;
        end
        post_hits = post_hits + 1;
      end

      initial begin
        #2;
        disable exp_blk;
        #20;
        $display("POST=%0d PASS=%0d FAIL=%0d", post_hits, pass_hits, fail_hits);
        $finish;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "POST=1 PASS=0 FAIL=0\n");
}

// =============================================================================
// ISM-7: Checkpoint lifecycle, $stop overwrite, $sampled() & upfront rejections
// =============================================================================

TEST(IsmLifecycleTest, LoadEarlierCheckpointAfterSvStopResumesCleanly) {
  TempDir tmp("stop_reload");
  const std::string sv = R"sv(
    module top;
      int stage = 0;
      initial begin
        stage = 1;
        #5;
        stage = 2;
        #5;
        $display("BEFORE_STOP stage=%0d t=%0t", stage, $time);
        $stop;
        stage = 3;
        $display("AFTER_STOP stage=%0d", stage);
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("ckpt_stop.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto ckpt_path = tmp.dir / "before_stop.ckpt";
  Kernel k(*design);

  // Run to t=5 (before $stop at t=10) and save checkpoint.
  auto r_mid = k.RunUntil(5);
  ASSERT_TRUE(r_mid.has_value()) << r_mid.error().Format();
  EXPECT_EQ(k.CurrentTime(), 5u);
  ASSERT_TRUE(k.SaveCheckpoint(ckpt_path).has_value());

  // Continue in batch Run() so it hits $stop (kStoppedBySvStop).
  auto r_stop = k.Run();
  ASSERT_TRUE(r_stop.has_value()) << r_stop.error().Format();
  EXPECT_EQ(r_stop->stop_event.reason, StopReason::kStopped);
  EXPECT_TRUE(k.IsFinished());

  // Load the earlier running checkpoint into the SAME stopped Kernel instance.
  ASSERT_TRUE(k.LoadCheckpoint(ckpt_path).has_value());
  EXPECT_EQ(k.CurrentTime(), 5u);
  EXPECT_FALSE(k.IsFinished());

  // Run again — must resume from t=5 and reach $stop at t=10 cleanly!
  auto r_replay = k.Run();
  ASSERT_TRUE(r_replay.has_value()) << r_replay.error().Format();
  EXPECT_EQ(r_replay->stop_event.reason, StopReason::kStopped);
  EXPECT_EQ(r_replay->end_time, 10u);
  EXPECT_EQ(r_replay->stdout_text, "BEFORE_STOP stage=2 t=10\n");
}

TEST(IsmLifecycleTest, MidSlotCheckpointAndSnapshotPreserveSampledValue) {
  TempDir tmp("sampled_midslot");
  const std::string sv = R"sv(
    module top;
      logic [7:0] sig = 8'h11;
      initial begin
        #10;
        sig = 8'hAA;
        #0;
        $display("LIVE=%02h SAMPLED=%02h t=%0t", sig, $sampled(sig), $time);
        $finish;
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("ckpt_sampled.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto ckpt_path = tmp.dir / "mid_slot.ckpt";
  Kernel k1(*design);

  // Advance to t=10 and step exactly 1 delta so `sig = 8'hAA` executes and the process yields at
  // `#0` while still inside time slot t=10 (`$sampled(sig)` MUST remain `8'h11`!).
  ASSERT_TRUE(k1.RunUntil(9).has_value());
  auto step_res = k1.StepDelta(1);
  ASSERT_TRUE(step_res.has_value()) << step_res.error().Format();
  ASSERT_EQ(k1.CurrentTime(), 10u);

  const auto sig_id = design->FindSignal("top.sig");
  ASSERT_TRUE(sig_id.has_value());
  ASSERT_EQ(k1.State().ReadEffective(*sig_id)->ToU64().value_or(0), 0xAAu);

  // Capture both a V3 checkpoint and a KernelSnapshot mid-slot!
  ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());
  const KernelSnapshot snap = k1.CaptureSnapshot();

  // 1. Restore checkpoint into a fresh Kernel and finish t=10: `$sampled(sig)` must still be 0x11!
  Kernel k2(*design);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt_path).has_value());
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(r2->stdout_text, "LIVE=aa SAMPLED=11 t=10\n");

  // 2. Verify KernelSnapshot captured the true Preponed state (0x11), not the mutated live state.
  EXPECT_TRUE(snap.preponed_captured);
  ASSERT_EQ(snap.preponed_state.SignalCount(), k1.State().SignalCount());
  EXPECT_EQ(snap.preponed_state.ReadEffective(*sig_id)->ToU64().value_or(0), 0x11u);
  EXPECT_EQ(snap.state.ReadEffective(*sig_id)->ToU64().value_or(0), 0xAAu);

  // Mutate k1 live state, restore snapshot, and finish t=10 to confirm $sampled() stays 0x11.
  ASSERT_TRUE(k1.ExternalDeposit(*sig_id, Logic4::FromU64(8, 0xFFu)).has_value());
  k1.RestoreSnapshot(snap);
  auto r1 = k1.Run();
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  EXPECT_EQ(r1->stdout_text, "LIVE=aa SAMPLED=11 t=10\n");
}

TEST(IsmLifecycleTest, SaveCheckpointRejectsActiveDpiTaskFiberAndExpectWaiter) {
  TempDir tmp("reject_nonckpt");

  // 1. Live `kDpiTaskResume` fiber must be rejected cleanly on SaveCheckpoint().
  {
    const std::string sv = R"sv(
      module top;
        export "DPI-C" task sv_wait_task;
        import "DPI-C" context task c_suspending_task();

        task sv_wait_task();
          #10;
        endtask

        initial begin
          c_suspending_task();
          $display("DPI_DONE t=%0t", $time);
        end
      endmodule
    )sv";

    auto design = frontend::CompileString("dpi_fiber_ckpt.sv", sv);
    ASSERT_TRUE(design.has_value()) << design.error().Format();

    uint32_t export_id = UINT32_MAX;
    for (const auto& sub : design->subprograms) {
      if (sub.dpi_c_name == "sv_wait_task" || sub.full_path.ends_with("sv_wait_task")) {
        export_id = sub.id;
        break;
      }
    }
    ASSERT_NE(export_id, UINT32_MAX);

    struct MockFiberSession : DpiTaskFiberSession {
      std::vector<DpiArgVal> args;
      bool aborted = false;
      DpiFiberYield ResumeFromExport(const std::vector<DpiArgVal>&, const DpiArgVal&,
                                     bool) override {
        return DpiFiberYield{.kind = DpiFiberYield::Kind::kCompleted};
      }
      std::vector<DpiArgVal>& ImportArgs() noexcept override { return args; }
      void Abort() noexcept override { aborted = true; }
    };

    struct MockDpiDispatcher : DpiDispatcher {
      uint32_t exp_id = 0;
      Result<DpiArgVal> CallImport(const ir::SimSubprogram&, std::string_view,
                                   std::vector<DpiArgVal>&) override {
        return DpiArgVal{};
      }
      std::unique_ptr<DpiTaskFiberSession> StartImportTaskFiber(
          const ir::SimSubprogram&, std::string_view, std::vector<DpiArgVal>& args,
          DpiFiberYield& first_yield) override {
        auto sess = std::make_unique<MockFiberSession>();
        sess->args = args;
        first_yield.kind = DpiFiberYield::Kind::kYieldForExport;
        first_yield.export_sub_id = exp_id;
        return sess;
      }
    };

    MockDpiDispatcher dispatcher;
    dispatcher.exp_id = export_id;

    Kernel k(*design);
    k.SetDpiDispatcher(&dispatcher);
    ASSERT_TRUE(k.RunUntil(5).has_value());

    const auto ckpt_path = tmp.dir / "dpi_fiber.ckpt";
    const Status st = k.SaveCheckpoint(ckpt_path);
    EXPECT_FALSE(st.has_value());
    EXPECT_FALSE(std::filesystem::exists(ckpt_path));

    // Finish cleanly so fiber completes without leaks.
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(r->stdout_text, "DPI_DONE t=10\n");
  }

  // 2. Process blocked on SVA `expect` must be rejected cleanly on SaveCheckpoint().
  {
    const std::string sv = R"sv(
      module top;
        logic clk = 0;
        logic req = 0;
        always #5 clk = ~clk;
        initial begin
          expect (@(posedge clk) req)
            $display("EXP_PASS");
          else
            $display("EXP_FAIL");
        end
        initial #20 $finish;
      endmodule
    )sv";

    auto design = frontend::CompileString("expect_ckpt.sv", sv);
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    Kernel k(*design);
    ASSERT_TRUE(k.RunUntil(2).has_value());

    const auto ckpt_path = tmp.dir / "expect_blocked.ckpt";
    const Status st = k.SaveCheckpoint(ckpt_path);
    EXPECT_FALSE(st.has_value());
    EXPECT_FALSE(std::filesystem::exists(ckpt_path));
  }
}

TEST(IsmLifecycleTest, V3CheckpointRoundTripPreservesBlockedIpcAndWaitStates) {
  TempDir tmp("v3_blocked_ipc");
  const std::string sv = R"sv(
    module top;
      semaphore sem;
      mailbox #(int) mb;
      event ev;
      int out_sem = 0;
      int out_mb = 0;
      int out_ev = 0;
      int out_delay = 0;

      initial begin
        sem = new(0);
        mb = new(0);
        fork
          begin
            sem.get(1);
            out_sem = 11;
          end
          begin
            int v;
            mb.get(v);
            out_mb = v;
          end
          begin
            @(ev);
            out_ev = 33;
          end
          begin
            #12;
            out_delay = 44;
          end
        join_none

        #10;
        sem.put(1);
        mb.put(22);
        -> ev;
        #5;
        $display("RES sem=%0d mb=%0d ev=%0d dly=%0d", out_sem, out_mb, out_ev, out_delay);
        $finish;
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("v3_ipc.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto ckpt_path = tmp.dir / "ipc_blocked.ckpt";
  {
    Kernel k1(*design);
    ASSERT_TRUE(k1.RunUntil(5).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());
  }

  auto meta = InspectCheckpoint(ckpt_path);
  ASSERT_TRUE(meta.has_value()) << meta.error().Format();
  EXPECT_EQ(meta->version, 3u);

  Kernel k2(*design);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt_path).has_value());
  auto res = k2.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "RES sem=11 mb=22 ev=33 dly=44\n");
}

// =============================================================================
// ISM-8: RunUntil(T) advancing before next event must NOT drop Postponed at T
// =============================================================================

TEST(IsmLifecycleTest, RunUntilAdvancesTimeWithoutDroppingPostponedAtTarget) {
  const std::string sv = R"sv(
    module top;
      logic [7:0] x = 8'd1;
      initial begin
        $monitor("MON t=%0t x=%0d", $time, x);
        #20;
        x = 8'd99;
        #5;
        $finish;
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("ism8_postponed.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  struct PostponedObserver : PhaseHook {
    std::vector<uint64_t> times;
    void OnPostponed(uint64_t time, const StateBuffer&) override { times.push_back(time); }
  };

  PostponedObserver obs;
  Kernel k(*design);
  k.SetPhaseHook(&obs);

  // Advance to t=10 (strictly before the next scheduled event at t=20).
  auto r1 = k.RunUntil(10);
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  EXPECT_EQ(k.CurrentTime(), 10u);
  EXPECT_TRUE(r1->hit_time_limit);

  // Deposit a new value on `x` (watched only by `$monitor`, no active processes woken!)
  // and register a ReadOnlySynch callback at t=10.
  const auto x_id = design->FindSignal("top.x");
  ASSERT_TRUE(x_id.has_value());
  ASSERT_TRUE(k.ExternalDeposit(*x_id, Logic4::FromU64(8, 42u)).has_value());

  bool ro_synch_ran = false;
  uint64_t ro_synch_time = UINT64_MAX;
  k.ScheduleReadOnlySynch([&]() {
    ro_synch_ran = true;
    ro_synch_time = k.CurrentTime();
  });

  // Settle t=10 via RunUntil(10): Postponed ($monitor, cbReadOnlySynch, OnPostponed) MUST run!
  auto r2 = k.RunUntil(10);
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_TRUE(ro_synch_ran);
  EXPECT_EQ(ro_synch_time, 10u);
  EXPECT_NE(r2->stdout_text.find("MON t=10 x=42\n"), std::string::npos) << r2->stdout_text;
  EXPECT_NE(std::ranges::find(obs.times, 10u), obs.times.end());

  // Finish simulation cleanly.
  auto r3 = k.Run();
  ASSERT_TRUE(r3.has_value()) << r3.error().Format();
  EXPECT_NE(r3->stdout_text.find("MON t=20 x=99\n"), std::string::npos) << r3->stdout_text;
}

// =============================================================================
// ISM-9: $finish + final block must preserve SimTermState (never clobber)
// =============================================================================

TEST(IsmLifecycleTest, FinishWithFinalBlockPreservesTermState) {
  TempDir tmp("ism9_final");
  const std::string sv = R"sv(
    module top;
      initial begin
        #5;
        $display("BEFORE_FINISH");
        $finish;
      end
      final begin
        $display("in_final");
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("ism9_final.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  auto r1 = k.Run();
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  EXPECT_EQ(r1->stdout_text, "BEFORE_FINISH\nin_final\n");
  EXPECT_TRUE(r1->finished_by_system_task);
  EXPECT_EQ(r1->stop_event.reason, StopReason::kFinished);
  EXPECT_TRUE(k.IsFinished());

  // Calling Run() again after final blocks ran must STILL report finished_by_system_task == true
  // and StopReason::kFinished (previously clobbered to false by RunFinalBlocksIfNeeded).
  auto r2 = k.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_TRUE(r2->finished_by_system_task);
  EXPECT_EQ(r2->stop_event.reason, StopReason::kFinished);
  EXPECT_TRUE(k.IsFinished());
  // Final block must NOT run a second time.
  EXPECT_EQ(r2->stdout_text, "BEFORE_FINISH\nin_final\n");

  // Checkpoint round-trip after $finish + final must also preserve term_state & final_blocks_ran.
  const auto ckpt_path = tmp.dir / "post_finish.ckpt";
  ASSERT_TRUE(k.SaveCheckpoint(ckpt_path).has_value());
  Kernel k2(*design);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt_path).has_value());
  EXPECT_TRUE(k2.IsFinished());
  auto r3 = k2.Run();
  ASSERT_TRUE(r3.has_value()) << r3.error().Format();
  EXPECT_TRUE(r3->finished_by_system_task);
  EXPECT_EQ(r3->stop_event.reason, StopReason::kFinished);
  EXPECT_TRUE(r3->stdout_text.empty());
}

}  // namespace
