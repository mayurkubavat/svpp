/// @file svpp_throughput_phase_profile_test.cpp
/// @brief End-to-end verification of Wave 2 cycle-throughput optimizations and live scheduler
///        phase profiling:
///        1. Incremental dirty-signal/dirty-array `CapturePreponedState` equivalence (deposit,
///           NBA, force/release, array writes, `$past` SVA sampling, checkpoint save/restore).
///        2. Full-SoC scaling & leak immunity (5,000+ idle signals, 1,000+ multi-signal flops,
///           dynamic multi-signal waits, `disable fork`, 500+ SVA assertions, FST wave dump,
///           `PhaseHook::WantsBranchDecisions()`, and `PhaseProfileStats` JSON/summary output).
///        3. Transitive `FuncCallIrExpr` scan in `$past()` avoiding full-state fallback snapshots
///           while preserving exact 4-state sampled values.
///        4. Precomputed GC roots + HVL-capable proc list + adaptive auto-GC threshold keeping
///           live handles in signals, forked procs, and SVA locals alive while reclaiming dead
///           objects cleanly under ASan/UBSan.

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <yyjson.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/control/sim_controller.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/profiler_debug.hpp"
#include "svpp/wavedb/fst.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

using svpp::ArrayId;
using svpp::Logic4;
using svpp::SignalId;
using svpp::StateBuffer;
using svpp::control::WaveDumpManager;
using svpp::frontend::CompileString;
using svpp::sim::Kernel;
using svpp::sim::ProfileReport;
using svpp::sim::RunOptions;
using svpp::sim::RuntimeHistoryStats;
using svpp::wavedb::FstRecorder;
using svpp::wavedb::FstWriter;
using svpp::wavedb::WaveDb;
using svpp::wavedb::WaveDbRecorder;

struct ScopedTempDir {
  std::filesystem::path dir;
  explicit ScopedTempDir(std::string_view tag) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = std::filesystem::temp_directory_path() / fmt::format("svpp_{}_{}", tag, stamp);
    std::filesystem::create_directories(dir);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

// =============================================================================
// 1. Incremental Dirty-Signal / Dirty-Array CapturePreponedState Equivalence
// =============================================================================

TEST(SvppThroughputPhaseProfileTest, StateBufferDirtySyncMatchesFullCopy) {
  StateBuffer live;
  constexpr uint32_t kNumSigs = 256u;
  for (uint32_t i = 0; i < kNumSigs; ++i) {
    const uint32_t w = (i % 4u == 0u) ? 72u : ((i % 2u == 0u) ? 32u : 8u);
    const bool four_state = (i % 3u != 0u);
    (void)live.AddSignal(w, false, four_state, Logic4::FromU64(w, i, false));
  }
  const ArrayId arr0 = live.AddArray(16u, 32u, false, true, Logic4::Zero(16u, false));
  const ArrayId arr1 = live.AddArray(64u, 16u, false, true, Logic4::AllX(64u, false));
  ASSERT_TRUE(arr0.IsValid());
  ASSERT_TRUE(arr1.IsValid());

  live.EnableDirtyTracking(true);
  EXPECT_TRUE(live.HasDirtyTracking());

  StateBuffer incremental;
  StateBuffer reference;
  incremental.CopyAllPlanesFrom(live);
  reference.CopyAllPlanesFrom(live);
  live.ResetDirtyTracking();
  EXPECT_EQ(live.DirtySignalCount(), 0u);

  // Step 1: Exercise Deposit, DepositWithChange, Force, ForceSlice, Release, ReleaseSlice,
  // DepositWordUnchecked, DepositTwoStateUnforcedWordUnchecked, and WriteArrayElem.
  ASSERT_TRUE(live.Deposit(SignalId(0u), Logic4::FromU64(72u, 0x123456789ULL, false)).has_value());
  Logic4 prev_v;
  Logic4 new_v;
  ASSERT_TRUE(
      live.DepositWithChange(SignalId(4u), Logic4::AllX(72u, false), prev_v, new_v).has_value());
  ASSERT_TRUE(live.Force(SignalId(5u), Logic4::FromU64(8u, 0xA5u, false)).has_value());
  ASSERT_TRUE(live.ForceSlice(SignalId(8u), 4u, 8u, Logic4::FromU64(8u, 0x5Au, false)).has_value());
  // Deposit under an active force mutates underlying driven plane -> must still mark dirty!
  ASSERT_TRUE(live.Deposit(SignalId(5u), Logic4::FromU64(8u, 0x3Cu, false)).has_value());
  (void)live.DepositWordUnchecked(SignalId(2u), 0xDEADBEEFu, 0u);
  (void)live.DepositTwoStateUnforcedWordUnchecked(SignalId(3u), 0x77u);
  ASSERT_TRUE(live.WriteArrayElem(arr0, 7u, Logic4::FromU64(16u, 0xCAFEu, false)).has_value());
  ASSERT_TRUE(
      live.WriteArrayElem(arr1, 12u, Logic4::FromU64(64u, 0xF00DCAFE1234ULL, false)).has_value());

  const size_t synced1 = incremental.SyncAllPlanesFrom(live, true);
  reference.CopyAllPlanesFrom(live);
  EXPECT_GT(synced1, 0u);
  EXPECT_LT(synced1, kNumSigs);
  EXPECT_EQ(live.DirtySignalCount(), 0u);
  EXPECT_EQ(incremental, reference);

  // Step 2: Release forced signals and verify underlying driven values sync identically.
  ASSERT_TRUE(live.Release(SignalId(5u)).has_value());
  ASSERT_TRUE(live.ReleaseSlice(SignalId(8u), 4u, 8u).has_value());
  const size_t synced2 = incremental.SyncAllPlanesFrom(live, true);
  reference.CopyAllPlanesFrom(live);
  EXPECT_EQ(synced2, 2u);
  EXPECT_EQ(incremental, reference);

  // Step 3: Trigger >25% dirty overflow fallback and verify exact equivalence.
  for (uint32_t i = 0; i < 100u; ++i) {
    ASSERT_TRUE(live.Deposit(SignalId(i), Logic4::FromU64(8u, i + 1u, false)).has_value());
  }
  const size_t synced3 = incremental.SyncAllPlanesFrom(live, true);
  reference.CopyAllPlanesFrom(live);
  EXPECT_EQ(synced3, kNumSigs);
  EXPECT_EQ(incremental, reference);
}

TEST(SvppThroughputPhaseProfileTest, IncrementalPreponedEndToEndWithCheckpointAndPast) {
  ScopedTempDir tmp("preponed_ckpt");
  const auto ckpt_path = tmp.dir / "mid.svppckpt";

  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic [7:0] d = 8'h00;
      logic [7:0] q = 8'h00;
      logic [7:0] mem [0:7];
      logic [7:0] forced_sig = 8'h01;
      int past_ok = 0;
      int past_bad = 0;

      always #5 clk = ~clk;

      always_ff @(posedge clk) begin
        q <= d;
      end

      // Exercises Preponed sampling of signals, forced signals, and unpacked arrays.
      p_past_q: assert property (@(posedge clk) (d > 8'h02) |-> ($past(d) == (d - 8'h01)))
        past_ok = past_ok + 1;
        else past_bad = past_bad + 1;

      p_past_mem: assert property (@(posedge clk) (d > 8'h02) |-> ($past(mem[2]) == (d - 8'h01)))
        past_ok = past_ok + 1;
        else past_bad = past_bad + 1;

      initial begin
        $assertvacuousoff;
        for (int i = 0; i < 8; i++) begin
          mem[i] = 8'h00;
        end
        for (int c = 1; c <= 12; c++) begin
          @(negedge clk);
          d = c[7:0];
          mem[2] = c[7:0];
          if (c == 4) begin
            force forced_sig = 8'hAA;
          end else if (c == 8) begin
            release forced_sig;
          end
        end
        @(posedge clk);
        #1;
        $display("END q=%0h mem2=%0h fs=%0h ok=%0d bad=%0d", q, mem[2], forced_sig, past_ok,
                 past_bad);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("preponed_e2e.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Run 1: Uninterrupted reference run (verifies `$past` on both signals and arrays).
  RunOptions ro;
  ro.profile.phase_profile = true;
  Kernel k_ref(*design, ro);
  auto r_ref = k_ref.Run();
  ASSERT_TRUE(r_ref.has_value()) << r_ref.error().Format();
  EXPECT_EQ(r_ref->assertions_failed, 0u);
  // IEEE 1800-2023 §10.6.2: releasing a forced variable holds the forced value (8'haa).
  EXPECT_NE(r_ref->stdout_text.find("END q=c mem2=c fs=aa"), std::string::npos)
      << r_ref->stdout_text;
  EXPECT_NE(r_ref->stdout_text.find("bad=0"), std::string::npos) << r_ref->stdout_text;

  // Run 2: Checkpoint mid-simulation (while `forced_sig` is actively forced!), restore, and finish.
  // Verify exact RTL signal/array/force state equivalence after restore + incremental Preponed
  // sync.
  {
    Kernel k1(*design, ro);
    auto r1 = k1.RunUntil(52);
    ASSERT_TRUE(r1.has_value()) << r1.error().Format();
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());
  }
  Kernel k2(*design, ro);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt_path).has_value());
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_NE(r2->stdout_text.find("END q=c mem2=c fs=aa"), std::string::npos) << r2->stdout_text;
  const auto q_sid = design->FindSignal("top.q");
  const auto fs_sid = design->FindSignal("top.forced_sig");
  ASSERT_TRUE(q_sid.has_value() && fs_sid.has_value());
  EXPECT_EQ(k2.State().ReadEffective(*q_sid).value(), k_ref.State().ReadEffective(*q_sid).value());
  EXPECT_EQ(k2.State().ReadEffective(*fs_sid).value(),
            k_ref.State().ReadEffective(*fs_sid).value());
  EXPECT_EQ(k2.State().ReadArrayElem(ArrayId(0u), 2u).value(),
            k_ref.State().ReadArrayElem(ArrayId(0u), 2u).value());

  const ProfileReport prof = k_ref.CaptureProfileReport();
  EXPECT_TRUE(prof.phase_stats.enabled);
  EXPECT_GT(prof.phase_stats.preponed_sync_calls, 10u);
  EXPECT_GT(prof.phase_stats.total_dirty_signals_synced, 0u);
}

// =============================================================================
// 2. Scaling, Leak Immunity, WantsBranchDecisions() & Live Phase Profiler
// =============================================================================

TEST(SvppThroughputPhaseProfileTest, ScalingNoWaiterLeakBranchHookAndPhaseProfile) {
  ScopedTempDir tmp("scale_phase");
  const auto fst_path = tmp.dir / "scale.fst";

  // 5,000+ idle signals, 1,000+ multi-signal @(posedge clk or negedge rst_n) flops,
  // dynamic multi-signal wait loop, UVM-style disable fork, and 500+ concurrent SVA assertions.
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst_n = 1'b0;
      logic en = 1'b0;
      logic valid = 1'b1;
      int dyn_ticks = 0;
      int fork_cancels = 0;

      always #5 clk = ~clk;

      genvar i, j;
      generate
        for (i = 0; i < 100; i = i + 1) begin : g_idle_hi
          for (j = 0; j < 50; j = j + 1) begin : g_idle_lo
            logic idle_wire;
          end
        end
      endgenerate

      genvar f;
      generate
        for (f = 0; f < 1000; f = f + 1) begin : g_ff
          logic [3:0] q;
          always_ff @(posedge clk or negedge rst_n) begin
            if (!rst_n) begin
              q <= 4'h0;
            end else if (en) begin
              q <= q + 4'h1;
            end
          end
        end
      endgenerate

      genvar a;
      generate
        for (a = 0; a < 500; a = a + 1) begin : g_sva
          p_chk: assert property (@(posedge clk) disable iff (!rst_n) en |-> valid);
        end
      endgenerate

      // True dynamic multi-signal wait loop: rst_n stays high while clk toggles 220+ times!
      initial begin
        #12;
        for (int k = 0; k < 210; k = k + 1) begin
          @(posedge clk or negedge rst_n);
          dyn_ticks = dyn_ticks + 1;
        end
      end

      // Repeated UVM-style fork + disable fork cancelling waiters on idle signals.
      initial begin
        #15;
        for (int r = 0; r < 20; r = r + 1) begin
          fork
            begin
              @(posedge clk);
            end
            begin
              @(negedge rst_n);
            end
          join_any
          disable fork;
          fork_cancels = fork_cancels + 1;
        end
      end

      initial begin
        rst_n = 1'b0;
        en = 1'b0;
        #12;
        rst_n = 1'b1;
        for (int c = 0; c < 220; c = c + 1) begin
          @(negedge clk);
          en = (c % 20 == 0) ? 1'b1 : 1'b0;
        end
        @(posedge clk);
        #1;
        $display("SCALE dyn=%0d forks=%0d q0=%0h", dyn_ticks, fork_cancels, g_ff[0].q);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("scale_soc.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_GE(design->signals.size(), 6000u);
  ASSERT_GE(design->assertions.size(), 500u);

  // Verify PhaseHook::WantsBranchDecisions() capability query across all recorder types.
  WaveDb wdb;
  WaveDbRecorder wdb_rec(wdb, *design);
  EXPECT_TRUE(wdb_rec.WantsBranchDecisions());

  FstWriter fst_writer;
  ASSERT_TRUE(fst_writer.Open(fst_path, *design).has_value());
  FstRecorder fst_only(fst_writer, *design);
  EXPECT_FALSE(fst_only.WantsBranchDecisions());

  FstRecorder fst_chained(fst_writer, *design, &wdb_rec);
  EXPECT_TRUE(fst_chained.WantsBranchDecisions());

  WaveDumpManager dump_mgr(*design);
  EXPECT_FALSE(dump_mgr.WantsBranchDecisions());
  dump_mgr.SetChainedHook(&wdb_rec);
  EXPECT_TRUE(dump_mgr.WantsBranchDecisions());
  dump_mgr.SetChainedHook(nullptr);
  EXPECT_FALSE(dump_mgr.WantsBranchDecisions());

  RunOptions ro;
  ro.plusargs = {"svpp_phase_profile"};
  Kernel kernel(*design, ro);
  fst_only.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&fst_only);

  // Run to cycle 20 and sample dynamic waiter count.
  ASSERT_TRUE(kernel.RunUntil(220).has_value());
  const RuntimeHistoryStats stats_early = kernel.HistoryStats();
  EXPECT_GE(stats_early.static_edge_waiter_entries, 2000u);
  EXPECT_LE(stats_early.dynamic_waiter_entries, 16u);

  // Run remaining 200+ cycles to completion.
  auto res = kernel.Run();
  kernel.SetPhaseHook(nullptr);
  ASSERT_TRUE(fst_writer.Close().has_value());
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const RuntimeHistoryStats stats_late = kernel.HistoryStats();
  EXPECT_LE(stats_late.dynamic_waiter_entries, 16u);
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_GT(res->assertions_passed, 500u);
  EXPECT_GT(res->assertions_vacuous, 500u * 150u);
  // Vacuous AssertionEvents must NOT accumulate unboundedly in default mode.
  EXPECT_LT(res->assertion_events.size(), 10000u);
  EXPECT_NE(res->stdout_text.find("SCALE dyn=210 forks=20"), std::string::npos) << res->stdout_text;

  // Verify PhaseProfileStats populated non-zero counters and formats cleanly to JSON & summary.
  const ProfileReport rep = kernel.CaptureProfileReport();
  EXPECT_TRUE(rep.enabled);
  EXPECT_TRUE(rep.phase_stats.enabled);
  EXPECT_GE(rep.phase_stats.total_timesteps, 200u);
  EXPECT_GT(rep.phase_stats.preponed_sync_calls, 200u);
  EXPECT_GT(rep.phase_stats.active_eval_calls, 200u);
  EXPECT_GE(rep.phase_stats.nba_commit_calls, 11u);
  EXPECT_GT(rep.phase_stats.signal_fanout_calls, 200u);
  EXPECT_GT(rep.phase_stats.sva_eval_calls, 150u);
  EXPECT_GT(rep.phase_stats.wave_dump_calls, 200u);
  EXPECT_GT(rep.phase_stats.total_dirty_signals_synced, 0u);

  const std::string summary = rep.FormatSummary();
  EXPECT_NE(summary.find("Phase Profile"), std::string::npos) << summary;
  EXPECT_NE(summary.find("preponed_sync"), std::string::npos) << summary;
  EXPECT_NE(summary.find("sva_eval"), std::string::npos) << summary;

  const std::string json = rep.ToJson();
  yyjson_doc* jdoc = yyjson_read(json.data(), json.size(), 0);
  ASSERT_NE(jdoc, nullptr) << json;
  yyjson_val* jroot = yyjson_doc_get_root(jdoc);
  yyjson_val* jps = yyjson_obj_get(jroot, "phase_stats");
  ASSERT_NE(jps, nullptr) << json;
  EXPECT_TRUE(yyjson_get_bool(yyjson_obj_get(jps, "enabled")));
  EXPECT_GE(yyjson_get_uint(yyjson_obj_get(jps, "total_timesteps")), 200u);
  EXPECT_GT(yyjson_get_uint(yyjson_obj_get(jps, "sva_eval_calls")), 150u);
  yyjson_doc_free(jdoc);
}

// =============================================================================
// 3. SVA Transitive FuncCallIrExpr in $past() Avoids Full-State Fallback
// =============================================================================

TEST(SvppThroughputPhaseProfileTest, SvaTransitiveFuncCallPastAvoidsFullSnapshot) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic [3:0] a = 4'b0000;
      logic [3:0] b = 4'b0000;
      logic [3:0] cfg_mask = 4'b1111;
      logic [3:0] expected_prev = 4'b0000;
      logic check_en = 1'b0;
      int pass_cnt = 0;
      int fail_cnt = 0;

      // Add extra idle signals so full fallback vs sparse tracked count is unambiguous.
      genvar i;
      generate
        for (i = 0; i < 64; i = i + 1) begin : g_pad
          logic [7:0] pad;
        end
      endgenerate

      always #5 clk = ~clk;

      function automatic logic [3:0] leaf_mask(input logic [3:0] v);
        return v & cfg_mask;
      endfunction

      function automatic logic [3:0] combine_val(input logic [3:0] x, input logic [3:0] y);
        return leaf_mask(x ^ y);
      endfunction

      p_func_past: assert property (
          @(posedge clk) check_en |-> ($past(combine_val(a, b)) === expected_prev))
        pass_cnt = pass_cnt + 1;
        else fail_cnt = fail_cnt + 1;

      initial begin
        $assertvacuousoff;
        // Cycle 1: a=4'b1010, b=4'b0110, cfg_mask=4'b1100 => combine = (4'b1100 & 4'b1100) = 4'b1100
        @(negedge clk);
        a = 4'b1010;
        b = 4'b0110;
        cfg_mask = 4'b1100;
        check_en = 1'b0;

        // Cycle 2: check $past(combine_val(a,b)) === 4'b1100; set 4-state X in a[1].
        @(negedge clk);
        expected_prev = 4'b1100;
        check_en = 1'b1;
        a = 4'b10x1;
        b = 4'b0001;
        cfg_mask = 4'b1111;

        // Cycle 3: check $past(combine_val(a,b)) === 4'b10x0 (4-state exact!).
        @(negedge clk);
        expected_prev = 4'b10x0;
        check_en = 1'b1;
        a = 4'b0000;
        b = 4'b0000;

        @(posedge clk);
        #1;
        $display("PAST_FUNC pass=%0d fail=%0d", pass_cnt, fail_cnt);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("sva_func_past.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const RuntimeHistoryStats hst = kernel.HistoryStats();
  EXPECT_TRUE(hst.needs_sampled_history);
  EXPECT_FALSE(hst.sva_initial_snapshot_full_fallback);
  EXPECT_FALSE(hst.sva_history_any_full_fallback);
  EXPECT_GT(hst.sva_history_max_signals, 0u);
  EXPECT_LT(hst.sva_history_max_signals, 16u);
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_GE(res->assertions_passed, 2u);
  EXPECT_NE(res->stdout_text.find("PAST_FUNC pass=2 fail=0"), std::string::npos)
      << res->stdout_text;
}

// =============================================================================
// 4. Adaptive GC & Precomputed Roots Across Signals, Forked Procs & SVA Locals
// =============================================================================

TEST(SvppThroughputPhaseProfileTest, AdaptiveGcPrecomputedRootsSafeUnderAsan) {
  constexpr std::string_view kSv = R"sv(
    class Payload;
      int tag;
      int data[];
      function new(int t);
        tag = t;
        data = new[4];
        data[0] = t;
        data[3] = t + 7;
      endfunction
    endclass

    module top;
      logic clk = 1'b0;
      logic trig = 1'b0;
      int sva_seen_tag = 0;

      // 1,000 idle RTL signals + stateless flops that GC must NOT scan.
      genvar i;
      generate
        for (i = 0; i < 1000; i = i + 1) begin : g_rtl
          logic [7:0] r;
          always_ff @(posedge clk) begin
            r <= r + 8'h1;
          end
        end
      endgenerate

      always #5 clk = ~clk;

      Payload root_sig_obj;
      Payload sva_handoff_obj;
      int fork_ok = 0;
      event done_ev;

      property p_local_keep;
        Payload p;
        @(posedge clk) (trig, p = sva_handoff_obj) |=> (p != null && p.tag == 555 && p.data[3] == 562);
      endproperty
      a_local_keep: assert property (p_local_keep) sva_seen_tag = sva_seen_tag + 1;

      initial begin
        Payload local_live;
        Payload tmp_dead;
        $assertvacuousoff;
        root_sig_obj = new(777);
        local_live = new(888);
        sva_handoff_obj = new(555);

        fork
          begin
            Payload forked_live;
            forked_live = new(999);
            @(done_ev);
            if (forked_live.tag == 999 && forked_live.data[3] == 1006) begin
              fork_ok = 1;
            end
          end
        join_none

        @(negedge clk);
        trig = 1'b1;
        @(posedge clk);
        #1;
        trig = 1'b0;
        // Drop module-level reference AFTER Observed captured `p = sva_handoff_obj` so ONLY
        // the live SVA attempt local variable roots object 555 across GC!
        sva_handoff_obj = null;

        // Allocate 12,000 dead objects to trigger default adaptive GC (threshold >= 8192).
        for (int k = 0; k < 12000; k = k + 1) begin
          tmp_dead = new(k);
        end
        tmp_dead = null;

        @(posedge clk);
        -> done_ev;
        #2;
        $display("GC_ROOTS sig=%0d loc=%0d fork=%0d sva=%0d", root_sig_obj.tag,
                 local_live.data[3], fork_ok, sva_seen_tag);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("adaptive_gc_roots.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  RunOptions ro;
  ro.profile.phase_profile = true;
  EXPECT_EQ(ro.hvl_gc_threshold, svpp::sim::kDefaultHvlGcThreshold);
  EXPECT_EQ(ro.hvl_gc_threshold, 8192u);

  Kernel kernel(*design, ro);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_NE(res->stdout_text.find("GC_ROOTS sig=777 loc=895 fork=1 sva=1"), std::string::npos)
      << res->stdout_text;

  const auto gc = kernel.GcStats();
  EXPECT_GT(gc.collections, 0u);
  EXPECT_GE(gc.reclaimed_objects, 8000u);

  const ProfileReport rep = kernel.CaptureProfileReport();
  EXPECT_GT(rep.phase_stats.total_gc_runs, 0u);
  EXPECT_GT(rep.phase_stats.hvl_gc_calls, 0u);
}

// =============================================================================
// 5. Round 1 Regressions: Transitive Void Helper & Nested $past Depth + Single-Eval Antecedent
// =============================================================================

TEST(SvppThroughputPhaseProfileTest, SvaPastNestedDepthAndVoidHelperTaskCall) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic [7:0] secret_sig = 8'h00;
      logic [7:0] x = 8'h00;
      logic [7:0] exp_secret = 8'h00;
      logic [7:0] exp_x3 = 8'h00;
      logic check_en = 1'b0;
      int pass_cnt = 0;
      int fail_cnt = 0;

      genvar i;
      generate
        for (i = 0; i < 64; i = i + 1) begin : g_pad
          logic [7:0] pad;
        end
      endgenerate

      always #5 clk = ~clk;

      function automatic void read_secret(output logic [7:0] out_v);
        out_v = secret_sig;
      endfunction

      function automatic logic [7:0] wrap_secret();
        logic [7:0] v;
        read_secret(v);
        return v;
      endfunction

      function automatic logic [7:0] prev_x();
        return $past(x);
      endfunction

      // Tests TaskCallIrStmt (`read_secret`) inside $past() AND nested $past(prev_x(), 2) (depth 3).
      p_nested: assert property (
          @(posedge clk) check_en |-> ($past(wrap_secret()) === exp_secret &&
                                       $past(prev_x(), 2) === exp_x3))
        pass_cnt = pass_cnt + 1;
        else fail_cnt = fail_cnt + 1;

      initial begin
        $assertvacuousoff;
        // Cycle 1: x=8'h11, secret=8'hA1
        @(negedge clk);
        x = 8'h11;
        secret_sig = 8'hA1;
        check_en = 1'b0;

        // Cycle 2: x=8'h22, secret=8'hA2
        @(negedge clk);
        x = 8'h22;
        secret_sig = 8'hA2;

        // Cycle 3: x=8'h33, secret=8'hA3
        @(negedge clk);
        x = 8'h33;
        secret_sig = 8'hA3;

        // Cycle 4: $past(wrap_secret()) == 8'hA3, $past(prev_x(), 2) == x@cycle1 == 8'h11
        @(negedge clk);
        x = 8'h44;
        secret_sig = 8'hA4;
        exp_secret = 8'hA3;
        exp_x3 = 8'h11;
        check_en = 1'b1;

        // Cycle 5: $past(wrap_secret()) == 8'hA4, $past(prev_x(), 2) == x@cycle2 == 8'h22
        @(negedge clk);
        x = 8'h55;
        secret_sig = 8'hA5;
        exp_secret = 8'hA4;
        exp_x3 = 8'h22;
        check_en = 1'b1;

        @(posedge clk);
        #1;
        $display("NESTED_PAST pass=%0d fail=%0d", pass_cnt, fail_cnt);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("sva_nested_past.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const RuntimeHistoryStats hst = kernel.HistoryStats();
  EXPECT_TRUE(hst.needs_sampled_history);
  EXPECT_FALSE(hst.sva_initial_snapshot_full_fallback);
  EXPECT_FALSE(hst.sva_history_any_full_fallback);
  EXPECT_LT(hst.sva_history_max_signals, 16u);
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_EQ(res->assertions_passed, 2u);
  EXPECT_NE(res->stdout_text.find("NESTED_PAST pass=2 fail=0"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppThroughputPhaseProfileTest, SvaAntecedentPreCheckSingleEvalSideEffects) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic trigger = 1'b0;
      logic valid_ovl = 1'b0;
      logic valid_nonovl = 1'b0;
      int ovl_log[$];
      int nonovl_log[$];
      int ovl_pass = 0;
      int nonovl_pass = 0;

      always #5 clk = ~clk;

      function automatic logic check_and_inc_ovl();
        ovl_log.push_back(1);
        return trigger;
      endfunction

      function automatic logic check_and_inc_nonovl();
        nonovl_log.push_back(1);
        return trigger;
      endfunction

      p_ovl: assert property (@(posedge clk) check_and_inc_ovl() |-> valid_ovl)
        ovl_pass = ovl_pass + 1;

      p_nonovl: assert property (@(posedge clk) check_and_inc_nonovl() |=> valid_nonovl)
        nonovl_pass = nonovl_pass + 1;

      initial begin
        $assertvacuousoff;
        // 6 clock ticks after t=0 (plus t=5 initial posedge = 7 posedges total):
        // trigger=1 on cycles 2, 4, 5 (3 true, 4 false).
        // valid_ovl matches same cycle; valid_nonovl matches next cycle.
        @(negedge clk);
        trigger = 1'b0; valid_ovl = 1'b0; valid_nonovl = 1'b0;
        @(negedge clk);
        trigger = 1'b1; valid_ovl = 1'b1; valid_nonovl = 1'b0;
        @(negedge clk);
        trigger = 1'b0; valid_ovl = 1'b0; valid_nonovl = 1'b1;
        @(negedge clk);
        trigger = 1'b1; valid_ovl = 1'b1; valid_nonovl = 1'b0;
        @(negedge clk);
        trigger = 1'b1; valid_ovl = 1'b1; valid_nonovl = 1'b1;
        @(negedge clk);
        trigger = 1'b0; valid_ovl = 1'b0; valid_nonovl = 1'b1;

        @(posedge clk);
        #1;
        $display("SIDE_FX ovl_calls=%0d nonovl_calls=%0d ovl_p=%0d nonovl_p=%0d",
                 ovl_log.size(), nonovl_log.size(), ovl_pass, nonovl_pass);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("sva_side_fx_ante.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_EQ(res->assertions_passed, 6u);
  // Every posedge clk (7 posedges: t=5,15,25,35,45,55,65) must evaluate each antecedent EXACTLY
  // ONCE (never 10 = 7 + 3 double-evals on true cycles!).
  EXPECT_NE(res->stdout_text.find("SIDE_FX ovl_calls=7 nonovl_calls=7 ovl_p=3 nonovl_p=3"),
            std::string::npos)
      << res->stdout_text;
}

}  // namespace
