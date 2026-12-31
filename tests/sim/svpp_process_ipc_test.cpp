/// @file svpp_process_ipc_test.cpp
/// @brief Comprehensive GoogleTest suite for IEEE 1800-2023 §9 (Processes) & §15 (IPC).

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

svpp::Result<svpp::sim::RunResult> RunSv(std::string_view code,
                                         std::optional<uint64_t> max_time = std::nullopt) {
  auto design = svpp::frontend::CompileString("process_ipc_test.sv", std::string(code));
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::RunOptions opts;
  opts.max_time = max_time;
  svpp::sim::Kernel kernel(*design, std::move(opts));
  return kernel.Run();
}

TEST(SvppProcessIpcTest, ForkLocalWritebackJoinAnyNone) {
  constexpr std::string_view kSv = R"sv(
    class box;
      int v;
      function new(int x); v = x; endfunction
    endclass
    module top;
      initial begin
        int x;
        string s;
        box b;
        x = 0; s = "init"; b = null;

        fork
          begin #2; x = x + 10; s = "joined"; end
          begin #5; x = x + 20; b = new(77); end
        join
        $display("JOIN x=%0d s=%s b=%0d", x, s, (b != null ? b.v : -1));

        x = 1;
        fork
          begin #2; x = x + 5; end
          begin #10; x = x + 100; end
        join_any
        $display("ANY0 x=%0d", x);
        #15;
        $display("ANY1 x=%0d", x);

        x = 0;
        fork
          begin #3; x = 42; end
        join_none
        #6;
        $display("NONE x=%0d", x);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "JOIN x=30 s=joined b=77\n"
            "ANY0 x=6\n"
            "ANY1 x=106\n"
            "NONE x=42\n");
}

TEST(SvppProcessIpcTest, ForkAutomaticLoopCapture) {
  constexpr std::string_view kSv = R"sv(
    module top;
      initial begin
        int mask_a, mask_b, shared_sum;
        mask_a = 0; mask_b = 0; shared_sum = 0;

        for (int i = 0; i < 4; i++) begin
          fork
            automatic int k = i;
            begin
              #(k * 2 + 1);
              mask_a = mask_a | (1 << k);
              shared_sum = shared_sum + k;
            end
          join_none
        end

        for (int j = 0; j < 4; j++) begin
          automatic int m = j;
          fork
            begin
              #(m * 2 + 1);
              mask_b = mask_b | (1 << m);
            end
          join_none
        end

        wait fork;
        $display("A=%0d B=%0d SUM=%0d", mask_a, mask_b, shared_sum);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "A=15 B=15 SUM=6\n");
}

TEST(SvppProcessIpcTest, ForkJoinNoneInsideNestedFunctionsAndParenlessTask) {
  constexpr std::string_view kSv = R"sv(
    class watcher;
      int hits = 0;
      event ev;
      event stop_ev;
      function void start();
        m_spawn();
      endfunction
      function void m_spawn();
        fork
          m_loop;
        join_none
      endfunction
      task m_loop;
        fork
          begin
            while (1) begin
              @(ev);
              hits = hits + 1;
            end
          end
          @(stop_ev);
        join_any
        disable fork;
      endtask
    endclass
    module top;
      initial begin
        watcher w;
        w = new();
        w.start();
        #2; ->w.ev;
        #2; ->w.ev;
        #2; ->w.stop_ev;
        #2; ->w.ev;
        #2;
        $display("HITS=%0d", w.hits);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "HITS=2\n");
}

TEST(SvppProcessIpcTest, DisableNamedBlockSelfAndCrossProcess) {
  constexpr std::string_view kSv = R"sv(
    module top;
      initial begin
        int self_late, cross_late, cross_after;
        self_late = 0; cross_late = 0; cross_after = 0;

        begin : self_blk
          #2;
          disable self_blk;
          self_late = 1;
        end

        fork
          begin
            begin : target_blk
              #20;
              cross_late = 1;
            end
            cross_after = $time;
          end
          begin
            #5;
            disable target_blk;
          end
        join
        #25;
        $display("SELF=%0d CROSS_LATE=%0d CROSS_AFTER=%0d", self_late, cross_late, cross_after);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "SELF=0 CROSS_LATE=0 CROSS_AFTER=7\n");
}

TEST(SvppProcessIpcTest, ProcessSelfStatusKillRecursiveAndParenless) {
  constexpr std::string_view kSv = R"sv(
    class seq_sim;
      process m_proc;
      int child_late = 0;
      int grand_late = 0;
      task start();
        fork
          begin
            m_proc = std::process::self();
            fork
              begin #15; grand_late = 1; end
            join_none
            #20;
            child_late = 1;
          end
        join
      endtask
      function void stop_it();
        if (m_proc != null) begin
          m_proc.kill;
        end
      endfunction
    endclass
    module top;
      initial begin
        seq_sim s;
        process self_p, fp;
        self_p = process::self();
        $display("SELF_RUN=%0d", (self_p != null && self_p.status() == process::RUNNING));

        s = new();
        fork
          s.start();
        join_none
        #5;
        $display("WAIT_ST=%0d", (s.m_proc != null && s.m_proc.status() == process::WAITING));
        s.stop_it();
        $display("KILL_ST=%0d", (s.m_proc != null && s.m_proc.status() == std::process::KILLED));
        #25;
        $display("LATE c=%0d g=%0d", s.child_late, s.grand_late);

        fork
          begin fp = process::self(); #2; end
        join
        fp.kill();
        $display("FIN_ST=%0d", (fp.status() == process::FINISHED));
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "SELF_RUN=1\n"
            "WAIT_ST=1\n"
            "KILL_ST=1\n"
            "LATE c=0 g=0\n"
            "FIN_ST=1\n");
}

TEST(SvppProcessIpcTest, IndexedKillEvaluatesKeyOnceAndLeavesSiblingRunning) {
  constexpr std::string_view kSv = R"sv(
    module top;
      process pending[int];
      int calls;
      function automatic int next_key();
        calls++;
        return 42;
      endfunction
      initial begin
        calls = 0;
        fork
          begin pending[42] = process::self(); #10; $display("stale"); end
          begin pending[-1] = process::self(); #11; $display("sibling"); end
        join_none
        #5;
        pending[next_key()].kill();
        $display("killed=%0d calls=%0d", pending[42].status() == process::KILLED, calls);
        #7;
        $display("done=%0d", $time);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "killed=1 calls=1\nsibling\ndone=12\n");
}

TEST(SvppProcessIpcTest, IndexedFixedArrayRetainsDeclaredBoundsAndNullHandles) {
  constexpr std::string_view kSv = R"sv(
    module top;
      process pending[4:2];
      initial begin
        fork
          begin pending[4] = process::self(); #6; $display("stale"); end
          begin pending[2] = process::self(); #8; $display("sibling"); end
        join_none
        #1;
        $display("null=%0d", pending[3] == null);
        pending[4].kill();
        pending[2].await();
        $display("killed=%0d finished=%0d time=%0d", pending[4].status() == process::KILLED,
                 pending[2].status() == process::FINISHED, $time);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "null=1\nsibling\nkilled=1 finished=1 time=8\n");
}

TEST(SvppProcessIpcTest, FixedPackageAndStaticProcessArraysRetainIndependentSlots) {
  constexpr std::string_view kSv = R"sv(
    package work_pkg;
      process workers[5:7];
    endpackage
    class jobs;
      static process workers[9:7];
    endclass
    module top;
      initial begin
        fork
          begin work_pkg::workers[6] = process::self(); #5; $display("stale package"); end
          begin jobs::workers[7] = process::self(); #6; $display("stale static"); end
          begin jobs::workers[9] = process::self(); #8; $display("sibling"); end
        join_none
        #2;
        $display("null=%0d,%0d", work_pkg::workers[5] == null, jobs::workers[8] == null);
        work_pkg::workers[6].kill();
        jobs::workers[7].kill();
        jobs::workers[9].await();
        $display("killed=%0d,%0d time=%0d", work_pkg::workers[6].status() == process::KILLED,
                 jobs::workers[7].status() == process::KILLED, $time);
      end
    endmodule
  )sv";
  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "null=1,1\nsibling\nkilled=1,1 time=8\n");
}

TEST(SvppProcessIpcTest, IndexedClassFieldControlsProcessFromFunctionAndTask) {
  constexpr std::string_view kSv = R"sv(
    class owner;
      process pending[string];
      function void pause_job();
        pending["job"].suspend();
      endfunction
      task run_job();
        pending["job"] = process::self();
        #5;
        $display("woke=%0d", $time);
        #2;
      endtask
    endclass
    module top;
      owner obj;
      initial begin
        obj = new();
        fork obj.run_job(); join_none
        #1;
        obj.pause_job();
        $display("suspended=%0d", obj.pending["job"].status() == process::SUSPENDED);
        #6;
        obj.pending["job"].resume();
        obj.pending["job"].await();
        $display("done=%0d", $time);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "suspended=1\nwoke=7\ndone=9\n");
}

TEST(SvppProcessIpcTest, ProcessAwaitSuspendResumeAndEarlyResumeSafety) {
  constexpr std::string_view kSv = R"sv(
    module top;
      initial begin
        process p1, p2, p3, p4;
        event ev;
        int woke_ev, woke_early, step;
        p1 = null; p2 = null; p3 = null; p4 = null;
        woke_ev = 0; woke_early = 0; step = 0;

        // 1. await until FINISHED + immediate return on already-finished
        fork
          begin p1 = process::self(); #10; end
        join_none
        #1; p1.await();
        $display("AW1=%0t", $time);
        p1.await();
        $display("AW1B=%0t", $time);

        // 2. await until KILLED
        fork
          begin p2 = process::self(); #50; end
          begin #5; p2.kill(); end
        join_none
        #1; p2.await();
        $display("AW2=%0t", $time);

        // 3. suspend while waiting on @(ev), trigger ev while suspended, then resume
        fork
          begin p3 = process::self(); @(ev); woke_ev = $time; end
        join_none
        #2; p3.suspend();
        $display("SUSP=%0d", (p3.status() == process::SUSPENDED));
        #3; ->ev;
        #5;
        $display("PRE_RES=%0d", woke_ev);
        p3.resume();
        #2;
        $display("POST_RES=%0d", woke_ev);

        // 4. suspend + resume BEFORE delay expires must NOT wake early!
        fork
          begin p4 = process::self(); #20; woke_early = $time; end
        join_none
        #2; p4.suspend();
        #3; p4.resume();
        #5;
        $display("MID=%0d", woke_early);
        p4.await();
        $display("END=%0d", woke_early);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "AW1=10\n"
            "AW1B=10\n"
            "AW2=15\n"
            "SUSP=1\n"
            "PRE_RES=0\n"
            "POST_RES=25\n"
            "MID=0\n"
            "END=47\n");
}

TEST(SvppProcessIpcTest, ProcessSrandomAndRandstate) {
  constexpr std::string_view kSv = R"sv(
    module top;
      initial begin
        process p;
        int unsigned a1, a2, b1, b2, c2;
        string st;
        p = process::self();

        p.srandom(12345);
        a1 = $urandom();
        st = p.get_randstate();
        a2 = $urandom();

        p.srandom(12345);
        b1 = $urandom();
        b2 = $urandom();

        void'($urandom());
        p.set_randstate(st);
        c2 = $urandom();

        $display("SRANDOM_EQ=%0d STATE_EQ=%0d", (a1 == b1 && a2 == b2), (c2 == a2));
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "SRANDOM_EQ=1 STATE_EQ=1\n");
}

TEST(SvppProcessIpcTest, SuspendingTaskOutputInoutRefAndInternalFork) {
  constexpr std::string_view kSv = R"sv(
    class payload;
      int val;
      function new(int v); val = v; endfunction
    endclass
    class helper;
      event ev;
      payload stored;
      task wait_and_get(output payload out_p, inout int cnt, ref int ref_v);
        @(ev);
        out_p = stored;
        cnt = cnt + 5;
        ref_v = ref_v + 100;
      endtask
      task fork_out(output int res);
        fork
          begin #4; res = 88; end
        join
      endtask
    endclass
    module top;
      initial begin
        helper h;
        payload got;
        int cnt, rv, fo;
        h = new(); got = null; cnt = 3; rv = 2; fo = 0;

        fork
          begin #5; h.stored = new(321); ->h.ev; end
          begin h.wait_and_get(got, cnt, rv); end
        join
        h.fork_out(fo);
        $display("GOT=%0d CNT=%0d RV=%0d FO=%0d", (got != null ? got.val : -1), cnt, rv, fo);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "GOT=321 CNT=8 RV=102 FO=88\n");
}

TEST(SvppProcessIpcTest, SemaphoreFifoFairnessZeroAndKilledWaiter) {
  constexpr std::string_view kSv = R"sv(
    module top;
      initial begin
        semaphore sem;
        int order[$];
        process p1;
        int got2;
        sem = new(0);
        p1 = null; got2 = 0;

        // Zero-key edge cases
        sem.put(0);
        $display("Z=%0d", sem.try_get(0));
        sem.get(0);

        // Strict FIFO fairness: get(3) ahead of get(1)
        fork
          begin #1; sem.get(3); order.push_back(100 + $time); end
          begin #2; sem.get(1); order.push_back(200 + $time); end
          begin
            #5; sem.put(2);
            #5; sem.put(1);
            #5; sem.put(1);
          end
        join
        $display("FIFO=%0d,%0d", order[0], order[1]);

        // Killed head waiter (needing 2) when 1 key is ALREADY present immediately wakes waiter 2!
        fork
          begin p1 = process::self(); sem.get(2); end
          begin #2; sem.get(1); got2 = $time; end
          begin #4; sem.put(1); #2; p1.kill(); end
        join
        $display("KILLED_HEAD=%0d", got2);
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "Z=1\n"
            "FIFO=110,215\n"
            "KILLED_HEAD=21\n");
}

TEST(SvppProcessIpcTest, MailboxBoundedBlockingPeekGetChainAndTyped) {
  constexpr std::string_view kSv = R"sv(
    class pkt;
      int id;
      function new(int i); id = i; endfunction
    endclass
    module top;
      initial begin
        mailbox#(int) mb;
        mailbox#(string) ms;
        mailbox#(pkt) mp;
        int put_ord[$];
        int v, p1, p2, g1;
        string s;
        pkt pin, pout;

        mb = new(2);
        v = 999;
        $display("EMPTY=%0d:%0d:%0d", mb.try_get(v), mb.try_peek(v), v);

        mb.put(1); mb.put(2);
        $display("FULL=%0d", mb.try_put(3));

        fork
          begin #1; mb.put(3); put_ord.push_back(3); end
          begin #2; mb.put(4); put_ord.push_back(4); end
          begin #5; mb.get(v); #5; mb.get(v); end
        join
        mb.get(v); mb.get(v);
        $display("PUT_ORD=%0d,%0d", put_ord[0], put_ord[1]);

        p1 = 0; p2 = 0; g1 = 0;
        fork
          begin #1; mb.peek(p1); end
          begin #2; mb.peek(p2); end
          begin #3; mb.get(g1); end
          begin #6; mb.put(77); end
        join
        $display("PEEK_GET=%0d,%0d,%0d,num=%0d", p1, p2, g1, mb.num());

        ms = new(); ms.put("ok_str"); ms.get(s);
        mp = new(); pin = new(55); mp.put(pin); mp.get(pout);
        $display("TYPED=%s:%0d", s, (pout != null ? pout.id : -1));
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "EMPTY=0:0:999\n"
            "FULL=0\n"
            "PUT_ORD=3,4\n"
            "PEEK_GET=77,77,77,num=0\n"
            "TYPED=ok_str:55\n");
}

TEST(SvppProcessIpcTest, EventTriggerTriggeredMergeAndNull) {
  constexpr std::string_view kSv = R"sv(
    module top;
      initial begin
        event e1, e2, e3;
        int t1, t2, w1, w2;
        t1 = -1; t2 = -1; w1 = 0; w2 = 0;

        fork
          begin @(e1); t1 = $time; end
          begin #4; ->e1; end
        join
        fork
          begin @(e2); t2 = $time; end
          begin ->>e2; end
        join
        $display("TRIG=%0d,%0d,PERS=%0d", t1, t2, e2.triggered);
        #1;
        $display("NEXT=%0d", e2.triggered);

        e1 = e2;
        fork
          begin @(e2); w2 = 1; end
          begin #2; ->e1; end
        join
        fork
          begin @(e1); w1 = 1; end
          begin #2; ->e2; end
        join
        e3 = null;
        $display("MERGE=%0d,%0d,EQ=%0d,NULL=%0d", w2, w1, (e1 == e2), (e3 == null));
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "TRIG=4,4,PERS=1\n"
            "NEXT=0\n"
            "MERGE=1,1,EQ=1,NULL=1\n");
}

TEST(SvppProcessIpcTest, WaitOrderIrInOrderAndOutOfOrder) {
  using namespace svpp;
  ir::SimDesign design;
  design.scopes.push_back(ir::SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});

  auto add_event_sig = [&](std::string name) -> SignalId {
    const SignalId sid(static_cast<uint32_t>(design.signals.size()));
    design.signals.push_back(ir::SimSignal{
        .id = sid,
        .scope = ScopeId(0),
        .name = std::move(name),
        .full_path = "top.ev",
        .width = 64,
        .is_signed = false,
        .four_state = false,
        .hvl_kind = ir::HvlKind::kEvent,
    });
    return sid;
  };
  const SignalId ev_a = add_event_sig("a");
  const SignalId ev_b = add_event_sig("b");
  const SignalId ev_c = add_event_sig("c");

  auto make_sig_read = [](SignalId s) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::SignalReadExpr{.signal = s}});
  };
  auto make_display = [](std::string msg) {
    ir::DisplayIrStmt ds;
    ds.args.push_back(std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::StringConstExpr{.value = std::move(msg)}}));
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ds)});
  };
  auto make_delay = [](uint64_t d) {
    return std::make_unique<ir::IrStmt>(
        ir::IrStmt{.node = ir::DelayIrStmt{
                       .delay = std::make_unique<ir::IrExpr>(ir::IrExpr{
                           .node = ir::ConstExpr{.value = Logic4::FromU64(32, d, false)}}),
                       .body = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}}),
                   }});
  };
  auto make_trig = [](SignalId s) {
    return std::make_unique<ir::IrStmt>(
        ir::IrStmt{.node = ir::TriggerEventIrStmt{.non_blocking = false, .event_sig = s}});
  };

  // Process 0: wait_order(a, b, c) PASS else FAIL; then wait_order(a, b, c) PASS2 else FAIL2;
  ir::BlockIrStmt waiter_blk;
  {
    ir::WaitOrderIrStmt wo1;
    wo1.events.push_back(make_sig_read(ev_a));
    wo1.events.push_back(make_sig_read(ev_b));
    wo1.events.push_back(make_sig_read(ev_c));
    wo1.pass_stmt = make_display("WO1_PASS");
    wo1.fail_stmt = make_display("WO1_FAIL");
    waiter_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(wo1)}));
  }
  {
    ir::WaitOrderIrStmt wo2;
    wo2.events.push_back(make_sig_read(ev_a));
    wo2.events.push_back(make_sig_read(ev_b));
    wo2.events.push_back(make_sig_read(ev_c));
    wo2.pass_stmt = make_display("WO2_PASS");
    wo2.fail_stmt = make_display("WO2_FAIL");
    waiter_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(wo2)}));
  }
  design.processes.push_back(ir::SimProcess{
      .id = ProcessId(0),
      .scope = ScopeId(0),
      .kind = ir::SimProcessKind::kInitial,
      .body = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(waiter_blk)}),
  });

  // Process 1: triggers a->b->c (in order), then a->c->b (out of order).
  ir::BlockIrStmt trig_blk;
  trig_blk.stmts.push_back(make_delay(2));
  trig_blk.stmts.push_back(make_trig(ev_a));
  trig_blk.stmts.push_back(make_delay(2));
  trig_blk.stmts.push_back(make_trig(ev_b));
  trig_blk.stmts.push_back(make_delay(2));
  trig_blk.stmts.push_back(make_trig(ev_c));
  trig_blk.stmts.push_back(make_delay(2));
  trig_blk.stmts.push_back(make_trig(ev_a));
  trig_blk.stmts.push_back(make_delay(2));
  trig_blk.stmts.push_back(make_trig(ev_c));
  trig_blk.stmts.push_back(make_delay(2));
  trig_blk.stmts.push_back(make_trig(ev_b));
  design.processes.push_back(ir::SimProcess{
      .id = ProcessId(1),
      .scope = ScopeId(0),
      .kind = ir::SimProcessKind::kInitial,
      .body = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(trig_blk)}),
  });

  svpp::sim::Kernel kernel(design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "WO1_PASS\nWO2_FAIL\n");
}

TEST(SvppProcessIpcTest, DelayedNonblockingEventTriggerIr) {
  using namespace svpp;
  ir::SimDesign design;
  design.scopes.push_back(ir::SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  const SignalId ev_sig(0);
  design.signals.push_back(ir::SimSignal{
      .id = ev_sig,
      .scope = ScopeId(0),
      .name = "ev",
      .full_path = "top.ev",
      .width = 64,
      .is_signed = false,
      .four_state = false,
      .hvl_kind = ir::HvlKind::kEvent,
  });

  // Process 0: @(ev); $display("WOKE=%0t", $time);
  ir::DisplayIrStmt ds;
  ds.args.push_back(
      std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::StringConstExpr{.value = "WOKE=%0t"}}));
  ds.args.push_back(std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::SysFuncIrExpr{.kind = ir::SysFuncKind::kTime}}));
  design.processes.push_back(ir::SimProcess{
      .id = ProcessId(0),
      .scope = ScopeId(0),
      .kind = ir::SimProcessKind::kInitial,
      .body = std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node =
              ir::WaitEventHandleIrStmt{
                  .event_sig = ev_sig,
                  .body = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ds)}),
              }}),
  });

  // Process 1: ->> #5 ev;
  design.processes.push_back(ir::SimProcess{
      .id = ProcessId(1),
      .scope = ScopeId(0),
      .kind = ir::SimProcessKind::kInitial,
      .body = std::make_unique<ir::IrStmt>(
          ir::IrStmt{.node =
                         ir::TriggerEventIrStmt{
                             .non_blocking = true,
                             .event_sig = ev_sig,
                             .delay = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                 .node = ir::ConstExpr{.value = Logic4::FromU64(32, 5, false)}}),
                         }}),
  });

  svpp::sim::Kernel kernel(design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "WOKE=5\n");
}

TEST(SvppProcessIpcTest, DisplayPercentMHierarchicalScope) {
  constexpr std::string_view kSv = R"sv(
    package p_scope;
      function string whoami();
        string s;
        $swrite(s, "%m");
        return s;
      endfunction
    endpackage
    module top;
      initial begin
        $display("SCOPE=%s", p_scope::whoami());
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "SCOPE=p_scope::whoami\n");
}

TEST(SvppProcessIpcTest, DisableForkKillsReparentedGrandchildrenAndWaitForkScope) {
  constexpr std::string_view kSv = R"sv(
    module top;
      int sibling_done = 0;
      int inner_done = 0;
      int grandchild_ran = 0;
      int fn_killed_ran = 0;
      int wf_gc_ran = 0;
      time wf_done_t = 0;

      function void kill_my_children();
        disable fork;
      endfunction

      initial begin
        fork
          begin #30; sibling_done = 1; end
        join_none

        // 1. Reparented grandchild must be killed by `disable fork` after intermediate parent exits.
        fork
          begin
            fork
              begin
                fork
                  begin #20; grandchild_ran = 1; end
                join_none
                #1;
              end
              begin #5; inner_done = 1; end
            join_none
            #2;
            disable fork;
          end
        join

        // 2. `disable fork` inside a function kills the caller's descendants (`ExecSyncStmt`).
        fork
          begin
            fork
              begin #10; fn_killed_ran = 1; end
            join_none
            #1;
            kill_my_children();
          end
        join

        // 3. IEEE §9.6.1 vs §9.6.3: `wait fork` waits only on immediate children (not reparented
        //    grandchildren), while a subsequent `disable fork` still terminates the grandchild.
        fork
          begin
            fork
              begin
                fork
                  begin #25; wf_gc_ran = 1; end
                join_none
                #2;
              end
            join_none
            wait fork;
            wf_done_t = $time;
            disable fork;
          end
        join

        #40;
        $display("RES sib=%0d inner=%0d gc=%0d fn=%0d wfgc=%0d wft=%0t",
                 sibling_done, inner_done, grandchild_ran, fn_killed_ran, wf_gc_ran, wf_done_t);
        $finish;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "RES sib=1 inner=0 gc=0 fn=0 wfgc=0 wft=5\n");
}

TEST(SvppProcessIpcTest, ProcessStatusTransitionsRunningWaitingSuspendedKilled) {
  constexpr std::string_view kSv = R"sv(
    module top;
      process p_wait, p_susp, p_kill;
      initial begin
        $display("SELF=%0d", process::self().status());
        fork
          begin p_wait = process::self(); #10; end
          begin p_susp = process::self(); p_susp.suspend(); #1; end
          begin p_kill = process::self(); #100; end
        join_none
        #1;
        $display("PRE w=%0d s=%0d", p_wait.status(), p_susp.status);
        p_susp.resume();
        $display("RESUMED=%0d", p_susp.status());
        p_kill.kill();
        $display("KILLED=%0d", p_kill.status());
        #20;
        $display("DONE w=%0d s=%0d", p_wait.status(), p_susp.status());
        $finish;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "SELF=1\n"
            "PRE w=2 s=3\n"
            "RESUMED=1\n"
            "KILLED=4\n"
            "DONE w=0 s=0\n");
}


TEST(SvppProcessIpcTest, ArraysOfEventMailboxAndSemaphoreHandles) {
  constexpr std::string_view kSv = R"sv(
    class ipc_bank;
      event evs[2];
      mailbox mbs[2];
      semaphore sems[2];
    endclass

    module top;
      event ev_arr[2];
      event ev_q[$];
      event ev_aa[string];
      mailbox mb_arr[2];
      mailbox mb_q[$];
      mailbox mb_aa[int];
      semaphore sem_arr[2];
      semaphore sem_da[];
      int got_ev0 = 0;
      int got_ev1 = 0;
      int got_cls_ev = 0;

      initial begin
        automatic ipc_bank bank = new();
        int v0, v1, v2, v3, ok, sem_ok;

        ev_q.push_back(ev_arr[0]);
        ev_aa["e1"] = ev_arr[1];

        fork
          begin
            @(ev_q[0]);
            got_ev0 = 1;
          end
          begin
            @(ev_aa["e1"]);
            got_ev1 = 1;
          end
          begin
            @(bank.evs[1]);
            got_cls_ev = 1;
          end
        join_none

        #2;
        -> ev_arr[0];
        #2;
        -> ev_arr[1];
        #2;
        -> bank.evs[1];
        #2;
        $display("EV %0d %0d %0d", got_ev0, got_ev1, got_cls_ev);

        foreach (mb_arr[i]) begin
          mb_arr[i] = new();
          mb_arr[i].put((i + 1) * 10);
        end
        mb_q.push_back(mb_arr[0]);
        mb_aa[7] = mb_arr[1];
        mb_q[0].get(v0);
        mb_aa[7].get(v1);
        bank.mbs[0] = new();
        bank.mbs[0].put(42);
        bank.mbs[0].get(v2);
        $display("MB %0d %0d %0d", v0, v1, v2);

        sem_da = new[2];
        foreach (sem_arr[i]) begin
          sem_arr[i] = new(1);
          sem_da[i] = sem_arr[i];
        end
        ok = sem_da[0].try_get(1);
        sem_ok = sem_arr[0].try_get(1);
        sem_arr[0].put(1);
        v3 = sem_da[0].try_get(1);
        bank.sems[1] = new(2);
        bank.sems[1].get(2);
        $display("SEM %0d %0d %0d %0d", ok, sem_ok, v3, bank.sems[1].try_get(1));
      end
    endmodule
  )sv";

  auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "EV 1 1 1\n"
            "MB 10 20 42\n"
            "SEM 1 0 1 0\n");

  // Negative check: 1D `event ev_arr[2]` MUST reject 2D `foreach (ev_arr[i, j])`.
  constexpr std::string_view kBadEvForeach = R"sv(
    module top;
      event ev_arr[2];
      initial begin
        foreach (ev_arr[i, j]) begin
          -> ev_arr[i];
        end
      end
    endmodule
  )sv";
  auto bad = svpp::frontend::CompileString("bad_ev_foreach.sv", std::string(kBadEvForeach));
  ASSERT_FALSE(bad.has_value());

  // Negative check (Item #2): 1D class-field `mailbox mbs[2]` rejects `foreach (bank.mbs[i,j])`.
  constexpr std::string_view kBadClsMbForeach = R"sv(
    class ipc_bank2;
      mailbox mbs[2];
    endclass
    module top;
      initial begin
        automatic ipc_bank2 bank = new();
        foreach (bank.mbs[i, j]) begin
          $display("%0d %0d", i, j);
        end
      end
    endmodule
  )sv";
  auto bad_cls =
      svpp::frontend::CompileString("bad_cls_mb_foreach.sv", std::string(kBadClsMbForeach));
  ASSERT_FALSE(bad_cls.has_value());
}

// Regression S-18 / O-3 (Item #9): Struct fields holding `mailbox` and `semaphore` handles
// propagate `SliceIrExpr::hvl_kind` so runtime IPC method calls dispatch cleanly.
TEST(SvppProcessIpcTest, StructMailboxAndSemaphoreHandleDispatch) {
  constexpr std::string_view kSv = R"sv(
    module top;
      typedef struct {
        mailbox mb;
        semaphore sem;
      } ipc_wrap_t;

      ipc_wrap_t s;
      initial begin
        int v, got_try;
        s.mb = new();
        s.mb.put(42);
        s.mb.get(v);
        s.sem = new(1);
        s.sem.get(1);
        got_try = s.sem.try_get(1);
        s.sem.put(1);
        $display("S_IPC %0d %0d %0d", v, got_try, s.sem.try_get(1));
      end
    endmodule
  )sv";
  auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "S_IPC 42 0 1\n");
}

}  // namespace
