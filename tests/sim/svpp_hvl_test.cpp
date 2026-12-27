/// @file svpp_hvl_test.cpp
/// @brief End-to-end GoogleTest suite for Milestone C3 — Simulation-Only SV/HVL Runtime.
///
/// Exercises all five IEEE 1800-2023 Simulation-Only HVL pillars:
///   1. Dynamic concurrency: `fork..join`, `fork..join_any`, `fork..join_none`, `wait fork`,
///      `disable fork`.
///   2. IPC & synchronization: named `event` (`->`, `->>`, `@(ev)`, `ev.triggered`),
///      `semaphore` (`get`, `try_get`, `put`), bounded/unbounded `mailbox`.
///   3. Dynamic collections & strings: queues `[$]`, dynamic arrays `[]`, associative arrays
///      (`[int]` and `[string]`), `string` methods and `$sformatf`.
///   4. Interfaces, `virtual interface`, and `clocking` blocks (`#1step` Preponed sampling +
///   `##N`).
///   5. Non-`rand` OOP `class` (`new`, `extends`, `virtual` dispatch, `this`, `null`),
///      value-semantic `KernelSnapshot` rollback, and explicit rejection of `rand`/`constraint`/
///      `covergroup` under the Simulation-Only Track.

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include "svpp/base/error.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

svpp::Result<svpp::sim::RunResult> RunSv(std::string_view code,
                                         std::optional<uint64_t> max_time = std::nullopt) {
  auto design = svpp::frontend::CompileString("hvl_test.sv", std::string(code));
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::RunOptions opts;
  opts.max_time = max_time;
  svpp::sim::Kernel kernel(*design, std::move(opts));
  return kernel.Run();
}

TEST(SvppHvlTest, ForkJoinAllAnyNoneWaitAndDisable) {
  constexpr std::string_view kSv = R"sv(
    module top;
      int done_a, done_b, done_c, killed;
      initial begin
        done_a = 0; done_b = 0; done_c = 0; killed = 0;

        // 1. fork..join waits for all branches.
        fork
          begin #5; done_a = 1; end
          begin #10; done_b = 1; end
        join
        $display("JOIN t=%0t a=%0d b=%0d", $time, done_a, done_b);

        // 2. fork..join_any resumes after fastest branch, then wait fork drains the rest.
        fork
          begin #2; done_c = 1; end
          begin #8; done_c = 2; end
        join_any
        $display("ANY t=%0t c=%0d", $time, done_c);
        wait fork;
        $display("WAIT t=%0t c=%0d", $time, done_c);

        // 3. fork..join_none + disable fork kills background watchdog before it fires.
        fork
          begin #20; killed = 99; end
        join_none
        #3;
        disable fork;
        #25;
        $display("DISABLE t=%0t killed=%0d", $time, killed);
        $finish;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "JOIN t=10 a=1 b=1\n"
            "ANY t=12 c=1\n"
            "WAIT t=18 c=2\n"
            "DISABLE t=46 killed=0\n");
}

TEST(SvppHvlTest, NamedEventSemaphoreAndBoundedMailbox) {
  constexpr std::string_view kSv = R"sv(
    module top;
      event ev;
      semaphore sem;
      mailbox mb;
      int rx1, rx2, trig_flag, got_try;

      initial begin
        sem = new(1);
        mb = new(2);
        rx1 = 0; rx2 = 0; trig_flag = 0;

        // Semaphore try_get & blocking get/put across forked threads.
        got_try = sem.try_get(1);
        $display("SEM_TRY=%0d SEM_TRY2=%0d", got_try, sem.try_get(1));
        fork
          begin
            #4;
            sem.put(1);
          end
          begin
            sem.get(1);
            $display("SEM_GOT t=%0t", $time);
          end
        join

        // Named event `->` + `@(ev)` + `.triggered`
        fork
          begin
            @(ev);
            trig_flag = ev.triggered;
            $display("EV_WAKE t=%0t trig=%0d", $time, trig_flag);
          end
          begin
            #5;
            -> ev;
          end
        join

        // Bounded mailbox producer/consumer
        fork
          begin
            mb.put(11);
            mb.put(22);
            mb.put(33); // blocks until consumer pops!
            $display("MB_PUT3 t=%0t", $time);
          end
          begin
            #3;
            mb.get(rx1);
            #2;
            mb.get(rx2);
            $display("MB_RX=%0d,%0d num=%0d", rx1, rx2, mb.num());
          end
        join
        $finish;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "SEM_TRY=1 SEM_TRY2=0\n"
            "SEM_GOT t=4\n"
            "EV_WAKE t=9 trig=1\n"
            "MB_PUT3 t=12\n"
            "MB_RX=11,22 num=1\n");
}

TEST(SvppHvlTest, CollectionCardinalityWithoutParentheses) {
  constexpr std::string_view kSv = R"sv(
    module top;
      int q[$];
      int aa[int];
      int da[];
      class packet;
        int size;
        int num;
      endclass
      packet p;
      initial begin
        p = new();
        p.size = 88;
        p.num = 99;
        $display("fields %0d %0d", p.size, p.num);
        $display("empty %0d %0d %0d %0d %0d %0d", q.size, q.size(), aa.size, aa.size(),
                 aa.num, aa.num());
        q.push_back(42);
        aa[17] = 7;
        $display("one %0d %0d %0d %0d %0d %0d", q.size, q.size(), aa.size, aa.size(),
                 aa.num, aa.num());
        q.push_back(43);
        aa[27] = 8;
        aa[17] = 9;
        $display("many %0d %0d %0d %0d %0d %0d", q.size, q.size(), aa.size, aa.size(),
                 aa.num, aa.num());
        da = new[3];
        $display("dynamic %0d %0d", da.size, da.size());
        q.delete();
        aa.delete();
        da.delete();
        $display("cleared %0d %0d %0d %0d", q.size, aa.size, aa.num, da.size);
        $finish;
      end
    endmodule
  )sv";
  auto design = svpp::frontend::CompileString("cardinality.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  using svpp::sim::BackendKind;
  for (const auto backend : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    SCOPED_TRACE(static_cast<int>(backend));
    svpp::sim::Kernel kernel(*design, svpp::sim::RunOptions{.backend = backend, .threads = 4});
    const auto result = kernel.Run();
    ASSERT_TRUE(result.has_value()) << result.error().Format();
    EXPECT_EQ(result->fatal_count, 0u);
    EXPECT_EQ(result->stdout_text,
              "fields 88 99\n"
              "empty 0 0 0 0 0 0\n"
              "one 1 1 1 1 1 1\n"
              "many 2 2 2 2 2 2\n"
              "dynamic 3 3\n"
              "cleared 0 0 0 0\n");
  }
}

TEST(SvppHvlTest, BareQueueSizeRejectsUnmatchedTransaction) {
  constexpr std::string_view kSv = R"sv(
    module top;
      int expected[$];
      initial begin
        if (expected.size != 0) $fatal(1, "queue initially nonempty");
        expected.push_back(42);
        if (expected.size != 0) $fatal(1, "unmatched transaction");
        $display("PASS");
        $finish;
      end
    endmodule
  )sv";
  auto design = svpp::frontend::CompileString("scoreboard.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  using svpp::sim::BackendKind;
  for (const auto backend : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    SCOPED_TRACE(static_cast<int>(backend));
    svpp::sim::Kernel kernel(*design, svpp::sim::RunOptions{.backend = backend, .threads = 4});
    const auto result = kernel.Run();
    ASSERT_TRUE(result.has_value()) << result.error().Format();
    EXPECT_EQ(result->fatal_count, 1u);
    EXPECT_NE(result->stdout_text.find("unmatched transaction"), std::string::npos);
    EXPECT_EQ(result->stdout_text.find("PASS"), std::string::npos);
  }
}

TEST(SvppHvlTest, SeverityTasksWithoutArguments) {
  using svpp::sim::BackendKind;
  for (const std::string_view suffix : {";", "();"}) {
    SCOPED_TRACE(suffix);
    const std::string source = fmt::format(R"sv(module top; initial begin
  $info{0}
  $warning{0}
  $error{0}
  $display("continued");
  $fatal{0}
  $display("unreachable");
end endmodule
)sv",
                                           suffix);
    auto design = svpp::frontend::CompileString("severity%test.sv", source);
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    for (const auto backend : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
      SCOPED_TRACE(static_cast<int>(backend));
      svpp::sim::Kernel kernel(*design, svpp::sim::RunOptions{.backend = backend, .threads = 4});
      const auto result = kernel.Run();
      ASSERT_TRUE(result.has_value()) << result.error().Format();
      EXPECT_EQ(result->error_count, 1u);
      EXPECT_EQ(result->fatal_count, 1u);
      EXPECT_NE(result->stdout_text.find("$info"), std::string::npos);
      EXPECT_NE(result->stdout_text.find("$warning"), std::string::npos);
      EXPECT_NE(result->stdout_text.find("severity%test.sv:4:"), std::string::npos);
      EXPECT_NE(result->stdout_text.find("$error"), std::string::npos);
      EXPECT_NE(result->stdout_text.find("continued"), std::string::npos);
      EXPECT_NE(result->stdout_text.find("severity%test.sv:6:"), std::string::npos);
      EXPECT_NE(result->stdout_text.find("$fatal"), std::string::npos);
      EXPECT_EQ(result->stdout_text.find("unreachable"), std::string::npos);
    }
  }
}

TEST(SvppHvlTest, QueuesDynamicAssocArraysAndStrings) {
  constexpr std::string_view kSv = R"sv(
    module top;
      int q[$];
      int da[];
      int scores[string];
      string msg;
      string upper;
      int x;

      initial begin
        q.push_back(10);
        q.push_back(20);
        q.push_front(5);
        $display("Q size=%0d first=%0d last=%0d", q.size(), q[0], q[$]);
        x = q.pop_front();
        $display("Q pop=%0d size=%0d", x, q.size());

        da = new[4];
        da[0] = 100;
        da[3] = 400;
        $display("DA size=%0d d0=%0d d3=%0d", da.size(), da[0], da[3]);
        da.delete();
        $display("DA del_size=%0d", da.size());

        scores["alu"] = 42;
        scores["lsu"] = 99;
        $display("AA num=%0d ex_alu=%0d ex_fpu=%0d val=%0d",
                 scores.num(), scores.exists("alu"), scores.exists("fpu"), scores["lsu"]);

        msg = $sformatf("blk=%s val=%0d", "alu", scores["alu"]);
        upper = msg.toupper();
        $display("STR len=%0d msg=%s up=%s", msg.len(), msg, upper);
        $finish;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "Q size=3 first=5 last=20\n"
            "Q pop=5 size=2\n"
            "DA size=4 d0=100 d3=400\n"
            "DA del_size=0\n"
            "AA num=2 ex_alu=1 ex_fpu=0 val=99\n"
            "STR len=14 msg=blk=alu val=42 up=BLK=ALU VAL=42\n");
}

TEST(SvppHvlTest, InterfaceVirtualInterfaceAndClockingBlock) {
  constexpr std::string_view kSv = R"sv(
    interface bus_if(input logic clk);
      logic [7:0] data;
      clocking cb @(posedge clk);
        default input #1step output #0;
        input data;
      endclocking
    endinterface

    module top;
      logic clk;
      bus_if bus(clk);
      virtual bus_if vif;

      initial clk = 0;
      always #5 clk = ~clk;

      // Update bus.data on posedge clk (Active blocking `=`); clocking cb.data reads Preponed (#1step)!
      always @(posedge clk) begin
        bus.data = bus.data + 8'd10;
      end

      initial begin
        vif = bus;
        vif.data = 8'd1;
        ##1;
        #0;  // After Active update: `vif.data` is 11, while `bus.cb.data` & `vif.cb.data` sampled Preponed 1!
        $display("CYC1 t=%0t pre=%0d vpre=%0d cur=%0d", $time, bus.cb.data, vif.cb.data, vif.data);
        ##2;
        #0;
        $display("CYC3 t=%0t pre=%0d vpre=%0d cur=%0d", $time, bus.cb.data, vif.cb.data, vif.data);
        $finish;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "CYC1 t=5 pre=1 vpre=1 cur=11\n"
            "CYC3 t=25 pre=21 vpre=21 cur=31\n");
}

TEST(SvppHvlTest, ClassMethodsShareCompilationUnitVariables) {
  constexpr std::string_view kSv = R"sv(
    string label = "ENV";
    int visits = 7;
    class scoreboard;
      function void show();
        $display("label=%s visits=%0d", label, visits);
        label = "UPDATED";
        visits = visits + 1;
      endfunction
    endclass
    module bench;
      scoreboard a, b;
      initial begin
        a = new();
        b = new();
        a.show();
        b.show();
        $display("bench=%s visits=%0d", label, visits);
      end
    endmodule
  )sv";
  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "label=ENV visits=7\nlabel=UPDATED visits=8\nbench=UPDATED visits=9\n");
}

TEST(SvppHvlTest, CompilationUnitVariableShadowing) {
  constexpr std::string_view kSv = R"sv(
    package defaults;
      int tag = 12;
      class packaged;
        static int copy = tag;
        function int read(); return copy; endfunction
      endclass
    endpackage
    import defaults::*;
    int tag = 42;
    int next_tag = tag + 1;
    class reader;
      function int read(); return tag; endfunction
      function int next(); return next_tag; endfunction
      function int arg(input int tag); return tag; endfunction
    endclass
    class writer;
      int tag;
      function int set(); tag = 11; return tag; endfunction
    endclass
    module top;
      parameter int tag = 99;
      reader r;
      writer w;
      packaged p;
      initial begin
        r = new();
        w = new();
        p = new();
        $display("field=%0d arg=%0d unit=%0d module=%0d", w.set(), r.arg(3), r.read(), tag);
        $display("next=%0d package=%0d", r.next(), p.read());
      end
    endmodule
  )sv";
  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "field=11 arg=3 unit=42 module=99\nnext=43 package=12\n");
}

TEST(SvppHvlTest, ClassMethodsRejectInvisibleCompilationUnitVariables) {
  // A module-local declaration is not visible to a class outside it. Packages cannot
  // implicitly capture a variable declared at compilation-unit scope either.
  for (const auto* source : {
           R"sv(class reader;
                  function int read(); return tag; endfunction
                endclass
                module top; int tag = 42; endmodule)sv",
           R"sv(class reader;
                  function int read(); return tag; endfunction
                endclass
                int tag = 42;
                module top; endmodule)sv",
           R"sv(int tag = 42;
                package isolated;
                  class reader;
                    function int read(); return tag; endfunction
                  endclass
                endpackage
                module top; endmodule)sv",
       }) {
    auto res = svpp::frontend::CompileString("invisible.sv", source);
    ASSERT_FALSE(res.has_value()) << source;
    EXPECT_EQ(res.error().code, svpp::ErrorCode::kElaboration);
    EXPECT_NE(res.error().message.find("unknown identifier 'tag'"), std::string::npos);
  }
}

TEST(SvppHvlTest, CompilationUnitVariablesObservePreprocessedOrder) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      fmt::format("svpp_unit_{}", std::chrono::steady_clock::now().time_since_epoch().count());
  ASSERT_TRUE(std::filesystem::create_directory(dir));
  const auto use = dir / "use.sv";
  const auto decl = dir / "decl.sv";
  std::ofstream(use) << R"sv(
    `define TAG_VALUE tag
    class reader;
      function int read(); return `TAG_VALUE; endfunction
    endclass
    module top;
      reader r;
      initial begin r = new(); $display("%0d", r.read()); end
    endmodule
  )sv";
  std::ofstream(decl) << "int tag = 17;\n";
  auto bad = svpp::frontend::CompileFiles({use, decl});
  auto good = svpp::frontend::CompileFiles({decl, use});
  std::filesystem::remove_all(dir);
  ASSERT_FALSE(bad.has_value());
  EXPECT_NE(bad.error().message.find("unknown identifier 'tag'"), std::string::npos);
  ASSERT_TRUE(good.has_value()) << good.error().Format();
  svpp::sim::Kernel kernel(*good, {});
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "17\n");
}

TEST(SvppHvlTest, CompilationUnitInitializersAndRealValues) {
  const auto res = RunSv(R"sv(
    int tag = 42;
    string name = "ENV";
    real ratio = 1.25;
    class reader;
      static int copy = tag;
      static string title = name;
      function void show();
        $display("%0d %s %0.2f", copy, title, ratio);
        ratio = ratio + 0.25;
      endfunction
    endclass
    module top;
      parameter int tag = 99;
      reader r;
      initial begin r = new(); r.show(); $display("%0.2f", ratio); end
    endmodule
  )sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "42 ENV 1.25\n1.50\n");
}

TEST(SvppHvlTest, RejectUnsupportedCompilationUnitArrays) {
  for (const auto* dims : {"[0:1]", "[2]", "[][0:1]"}) {
    const auto res = RunSv(fmt::format("int items{}; module top; endmodule", dims));
    ASSERT_FALSE(res.has_value()) << dims;
    EXPECT_EQ(res.error().code, svpp::ErrorCode::kUnsupportedConstruct);
    EXPECT_NE(res.error().message.find("compilation-unit array 'items'"), std::string::npos);
  }
}

TEST(SvppHvlTest, DuplicateCompilationUnitVariableIsRejected) {
  const auto res = RunSv("int tag = 1; int tag = 2; module top; endmodule");
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().code, svpp::ErrorCode::kElaboration);
  EXPECT_NE(res.error().message.find("duplicate compilation-unit variable 'tag'"),
            std::string::npos);
}

TEST(SvppHvlTest, OopClassInheritanceVirtualDispatchAndSnapshotRollback) {
  constexpr std::string_view kSv = R"sv(
    class BaseTx;
      int id;
      function new(int init_id);
        this.id = init_id;
      endfunction
      virtual function int score();
        return this.id * 2;
      endfunction
    endclass

    class ChildTx extends BaseTx;
      int bonus;
      function new(int init_id, int init_bonus);
        this.id = init_id;
        this.bonus = init_bonus;
      endfunction
      virtual function int score();
        return this.id * 2 + this.bonus;
      endfunction
    endclass

    module top;
      BaseTx b;
      ChildTx c;
      int r1, r2;
      initial begin
        b = new(10);
        c = new(10, 7);
        r1 = b.score();
        b = c;  // Polymorphic upcast!
        r2 = b.score();
        $display("OOP r1=%0d r2=%0d is_null=%0d", r1, r2, (b == null));
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("oop.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  const svpp::sim::KernelSnapshot snap_t0 = kernel.CaptureSnapshot();
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "OOP r1=20 r2=27 is_null=0\n");

  // Verify value-semantic KernelSnapshot rollback restores both StateBuffer and HvlHeap cleanly.
  EXPECT_GT(kernel.Heap().ObjectCount(), 0u);
  kernel.RestoreSnapshot(snap_t0);
  EXPECT_EQ(kernel.CurrentTime(), 0u);
  EXPECT_EQ(kernel.Heap().ObjectCount(), 0u);
}

TEST(SvppHvlTest, RejectsRandConstraintAndCovergroupUnderSimOnlyTrack) {
  auto r_rand = RunSv("class C; rand int x; endclass module top; endmodule");
  ASSERT_FALSE(r_rand.has_value());
  EXPECT_EQ(r_rand.error().code, svpp::ErrorCode::kUnsupportedConstruct);

  auto r_cov = RunSv("module top; covergroup cg; endgroup endmodule");
  ASSERT_FALSE(r_cov.has_value());
  EXPECT_EQ(r_cov.error().code, svpp::ErrorCode::kUnsupportedConstruct);
}

TEST(SvppHvlTest, ParameterizedMixinTypedefChainsAcrossScopes) {
  constexpr std::string_view kSv = R"sv(
    package mix_pkg;
      class base_txn;
        int id;
        function new(int i = 0);
          id = i;
        endfunction
        virtual function string describe();
          return $sformatf("id=%0d", id);
        endfunction
      endclass

      class timestamp_mixin #(type BASE = base_txn) extends BASE;
        int ts;
        function new(int i = 0, int t = 0);
          super.new(i);
          ts = t;
        endfunction
        virtual function string describe();
          return $sformatf("%s@%0d", super.describe(), ts);
        endfunction
      endclass

      class tagged_mixin #(type BASE = base_txn) extends BASE;
        string label;
        function new(int i = 0, int t = 0, string l = "TAG");
          super.new(i, t);
          label = l;
        endfunction
        virtual function string describe();
          return $sformatf("[%s]%s", label, super.describe());
        endfunction
      endclass

      typedef timestamp_mixin#(base_txn) pkg_ts_t;
      typedef tagged_mixin#(pkg_ts_t) pkg_full_t;
    endpackage

    module top;
      import mix_pkg::*;
      typedef timestamp_mixin#(base_txn) mod_ts_t;
      typedef tagged_mixin#(mod_ts_t) mod_full_t;

      function automatic string make_sub_local();
        typedef timestamp_mixin#(base_txn) fn_ts_t;
        typedef tagged_mixin#(fn_ts_t) fn_full_t;
        fn_full_t obj = new(3, 99, "FN");
        return obj.describe();
      endfunction

      initial begin
        typedef timestamp_mixin#(base_txn) blk_ts_t;
        typedef tagged_mixin#(blk_ts_t) blk_full_t;
        automatic pkg_full_t a = new(1, 10, "PKG");
        automatic mod_full_t b = new(2, 20, "MOD");
        automatic blk_full_t c = new(7, 42, "BLK");
        $display("PKG=%s MOD=%s BLK=%s FN=%s", a.describe(), b.describe(), c.describe(),
                 make_sub_local());
        $finish;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "PKG=[PKG]id=1@10 MOD=[MOD]id=2@20 BLK=[BLK]id=7@42 FN=[FN]id=3@99\n");
}

TEST(SvppHvlTest, InterfaceNestedConcreteClassSingleAndDualInstancePerIeee622) {
  constexpr std::string_view kSv = R"sv(
    package bfm_pkg;
      virtual class bus_bfm_proxy;
        pure virtual task drive(input bit [7:0] d);
        pure virtual function bit [7:0] peek();
        pure virtual function int shadow_check();
      endclass

      class di_driver;
        protected bus_bfm_proxy bfm;
        function new(bus_bfm_proxy b);
          bfm = b;
        endfunction
        task send(bit [7:0] d);
          bfm.drive(d);
        endtask
      endclass
    endpackage

    interface bus_if(input logic clk);
      import bfm_pkg::*;
      logic [7:0] data = 8'h00;
      int shadowed = 999;

      class concrete_bfm extends bus_bfm_proxy;
        int shadowed;
        function new();
          shadowed = 77;
        endfunction
        virtual task drive(input bit [7:0] d);
          @(posedge clk);
          data <= d;
        endtask
        virtual function bit [7:0] peek();
          return data;
        endfunction
        virtual function int shadow_check();
          return shadowed;
        endfunction
      endclass

      concrete_bfm proxy = new();
    endinterface

    module top;
      import bfm_pkg::*;
      logic clk = 0;
      always #5 clk = ~clk;

      bus_if u_if0(.clk(clk));
      bus_if u_if1(.clk(clk));

      initial begin
        automatic di_driver d0 = new(u_if0.proxy);
        automatic di_driver d1 = new(u_if1.proxy);
        d0.send(8'h5A);
        d1.send(8'hA5);
        #1;
        $display("IF0=0x%02h/%02h IF1=0x%02h/%02h SH=%0d", u_if0.proxy.peek(), u_if0.data,
                 u_if1.proxy.peek(), u_if1.data, u_if0.proxy.shadow_check());
        $finish;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "IF0=0x5a/5a IF1=0xa5/a5 SH=77\n");
}

TEST(SvppHvlTest, StrictIeeeNewExpressionRejectionAndTypedConstructorCalls) {
  // Policy A (IEEE 1800-2023 §8.7): bare `return new(x);` must be rejected with compile error.
  constexpr std::string_view kBadReturnNew = R"sv(
    class box;
      int v;
      function new(int x); v = x; endfunction
    endclass
    class factory;
      function box make(int x);
        return new(x);
      endfunction
    endclass
    module top;
      initial begin
        factory f = new();
        box b = f.make(42);
      end
    endmodule
  )sv";
  auto bad_ret = svpp::frontend::CompileString("bad_ret_new.sv", std::string(kBadReturnNew));
  ASSERT_FALSE(bad_ret.has_value());
  EXPECT_EQ(bad_ret.error().code, svpp::ErrorCode::kElaboration);
  EXPECT_NE(bad_ret.error().message.find("IEEE 1800-2023 §8.7"), std::string::npos);

  // Policy A (IEEE 1800-2023 §8.7): `call(new(42))` must be rejected with compile error.
  constexpr std::string_view kBadArgNew = R"sv(
    class ev;
      int id;
      function new(int i); id = i; endfunction
    endclass
    module top;
      function void take(ev e); endfunction
      initial take(new(42));
    endmodule
  )sv";
  auto bad_arg = svpp::frontend::CompileString("bad_arg_new.sv", std::string(kBadArgNew));
  ASSERT_FALSE(bad_arg.has_value());
  EXPECT_EQ(bad_arg.error().code, svpp::ErrorCode::kElaboration);
  EXPECT_NE(bad_arg.error().message.find("IEEE 1800-2023 §8.7"), std::string::npos);

  // Legal IEEE 1800-2023 §8.8 typed constructor calls on declaration & blocking assignment RHS:
  // `Base b = Derived::new(7);`, `b = pkg::Derived::new(9);`, `Base g = G#(8)::new(3);`.
  constexpr std::string_view kGoodTypedNew = R"sv(
    package ctor_pkg;
      virtual class Base;
        pure virtual function int val();
      endclass

      class Derived extends Base;
        int x;
        function new(int a); x = a * 10; endfunction
        virtual function int val(); return x; endfunction
      endclass

      class Gen #(int W = 4) extends Base;
        int v;
        function new(int a); v = a + W; endfunction
        virtual function int val(); return v; endfunction
      endclass
    endpackage

    module top;
      import ctor_pkg::*;
      initial begin
        automatic Base b1 = Derived::new(7);
        Base b2;
        automatic Base b3 = Gen#(8)::new(3);
        b2 = ctor_pkg::Derived::new(9);
        $display("TYPED_NEW b1=%0d b2=%0d b3=%0d", b1.val(), b2.val(), b3.val());
        $finish;
      end
    endmodule
  )sv";
  auto good = RunSv(kGoodTypedNew);
  ASSERT_TRUE(good.has_value()) << good.error().Format();
  EXPECT_EQ(good->stdout_text, "TYPED_NEW b1=70 b2=90 b3=11\n");

  // Negative check: incompatible class in typed constructor call (`Other::new()` into `Base`).
  constexpr std::string_view kBadCompatTypedNew = R"sv(
    class Base; endclass
    class Other; endclass
    module top;
      initial begin
        automatic Base b = Other::new();
      end
    endmodule
  )sv";
  auto bad_compat =
      svpp::frontend::CompileString("bad_compat_new.sv", std::string(kBadCompatTypedNew));
  ASSERT_FALSE(bad_compat.has_value());
  EXPECT_EQ(bad_compat.error().code, svpp::ErrorCode::kElaboration);
  EXPECT_NE(bad_compat.error().message.find("not assignment-compatible"), std::string::npos);
}

TEST(SvppHvlTest, SemaphoreFifoPutGetNoDeadlock) {
  // Part 1: sem = new(0); P1 get(2), P2 get(3), P3 put(2) -> P1 wakes immediately while P2 waits,
  // then P3 put(3) wakes P2 without deadlock.
  // Part 2: Strict FIFO ordering when front waiter wants 2 keys and second waiter wants 1 key:
  // put(1) must NOT let second waiter jump ahead of first waiter; a second put(1) wakes P1 first,
  // and only put(1) after that wakes P2.
  constexpr std::string_view kSv = R"sv(
    module top;
      semaphore sem1, sem2;
      initial begin
        sem1 = new(0);
        fork
          begin
            sem1.get(2);
            $display("S1_P1 t=%0t", $time);
          end
          begin
            #1;
            sem1.get(3);
            $display("S1_P2 t=%0t", $time);
          end
          begin
            #5;
            sem1.put(2);
            #5;
            sem1.put(3);
          end
        join

        sem2 = new(0);
        fork
          begin
            sem2.get(2);
            $display("S2_P1 t=%0t", $time);
          end
          begin
            #1;
            sem2.get(1);
            $display("S2_P2 t=%0t", $time);
          end
          begin
            #5;
            sem2.put(1);
            #5;
            sem2.put(1);
            #5;
            sem2.put(1);
          end
        join
        $finish;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "S1_P1 t=5\n"
            "S1_P2 t=10\n"
            "S2_P1 t=20\n"
            "S2_P2 t=25\n");
}

TEST(SvppHvlTest, NestedChildSubInterfaceViaVirtualInterface) {
  constexpr std::string_view kSv = R"sv(
    interface leaf_if;
      logic [15:0] tag;
    endinterface

    interface sub_if;
      logic clk;
      logic [79:0] wide_data;
      int bumps;
      leaf_if u_leaf();
      function void bump();
        bumps = bumps + 1;
      endfunction
      function int get_bumps();
        return bumps;
      endfunction
    endinterface

    interface top_if;
      sub_if u_sub();
    endinterface

    class NestedVifDriver;
      virtual top_if vif;

      function new(virtual top_if v);
        this.vif = v;
      endfunction

      function void drive_sync(logic [79:0] v, logic [15:0] t);
        vif.u_sub.wide_data = v;
        vif.u_sub.u_leaf.tag = t;
        vif.u_sub.bump();
      endfunction

      task drive_nba_on_edge(logic [79:0] v, logic [15:0] t);
        @(posedge vif.u_sub.clk);
        vif.u_sub.wide_data <= v;
        vif.u_sub.u_leaf.tag <= t;
        vif.u_sub.bump();
      endtask

      function logic [79:0] read_wide();
        return vif.u_sub.wide_data;
      endfunction

      function logic [15:0] read_leaf_tag();
        return vif.u_sub.u_leaf.tag;
      endfunction

      function int read_bumps();
        return vif.u_sub.get_bumps();
      endfunction
    endclass

    module top;
      top_if u_top();

      initial begin
        u_top.u_sub.clk = 1'b0;
        u_top.u_sub.bumps = 0;
        #5 u_top.u_sub.clk = 1'b1;
        #5 u_top.u_sub.clk = 1'b0;
        #5 u_top.u_sub.clk = 1'b1;
      end

      initial begin
        NestedVifDriver drv;
        virtual sub_if sub_h;
        drv = new(u_top);
        drv.drive_sync(80'h1234_5678_9abc_def0_cafe, 16'h1122);
        sub_h = drv.vif.u_sub;
        $display("SYNC wide=%0h sub=%0h leaf=%0h bumps=%0d",
                 drv.read_wide(), sub_h.wide_data, drv.read_leaf_tag(), drv.read_bumps());
        drv.drive_nba_on_edge(80'hfeed_face_dead_beef_a55a, 16'h4242);
        #1;
        $display("NBA t=%0t wide=%0h leaf=%0h bumps=%0d",
                 $time, drv.read_wide(), drv.read_leaf_tag(), drv.read_bumps());
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("nested_sub_if_vif.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "SYNC wide=123456789abcdef0cafe sub=123456789abcdef0cafe leaf=1122 bumps=1\n"
            "NBA t=6 wide=feedfacedeadbeefa55a leaf=4242 bumps=2\n");
}

TEST(SvppHvlTest, VirtualInterfaceCrossScopeNameCollisionDispatchedByRuntimeScope) {
  constexpr std::string_view kSv = R"sv(
    interface sub_item_if;
      logic [15:0] sig;
    endinterface

    interface if_a;
      sub_item_if u_item();
      sub_item_if tag();
    endinterface

    interface if_b;
      string u_item;
      int tag[$];
    endinterface

    class CrossScopeClient;
      virtual if_a vif_a;
      virtual if_b vif_b;

      function new(virtual if_a a, virtual if_b b);
        this.vif_a = a;
        this.vif_b = b;
      endfunction

      function void exercise();
        vif_a.u_item.sig = 16'hBEEF;
        vif_b.u_item = "hello_svpp";
        vif_b.tag.push_back(11);
        vif_b.tag.push_back(22);
      endfunction

      function int check_all();
        return (vif_a.u_item.sig == 16'hBEEF) &&
               (vif_b.u_item.len() == 10) &&
               (vif_b.tag.size() == 2);
      endfunction
    endclass

    module top;
      // Plain packed signal with the same name as `if_b.tag` to catch static kNone short-circuit.
      logic [7:0] tag = 8'h5A;
      if_a u_a();
      if_b u_b();

      initial begin
        CrossScopeClient cli;
        int local_q[$];
        automatic bit cond0 = 1'b0;
        automatic bit cond1 = 1'b1;
        local_q.push_back(1);
        local_q.push_back(2);
        local_q.push_back(3);
        cli = new(u_a, u_b);
        cli.exercise();
        $display("COLLISION ok=%0d sig=%0h slen=%0d qsz=%0d top_tag=%0h tern=%0d/%0d",
                 cli.check_all(), cli.vif_a.u_item.sig, cli.vif_b.u_item.len(),
                 cli.vif_b.tag.size(), tag, (cond0 ? cli.vif_b.tag : local_q).size(),
                 (cond1 ? cli.vif_b.tag : local_q).size());
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("vif_cross_scope_collision.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "COLLISION ok=1 sig=beef slen=10 qsz=2 top_tag=5a tern=3/2\n");
}

TEST(SvppHvlTest, DynamicVifSideEffectReceiverEvaluatedStrictlyOnce) {
  constexpr std::string_view kSv = R"sv(
    interface leaf_se_if;
      logic [15:0] sig;
    endinterface

    interface mid_se_if;
      logic [79:0] wide_data;
      leaf_se_if u_leaf();
    endinterface

    interface top_se_if;
      mid_se_if u_sub();
      mid_se_if u_mid();
      int tag[$];
    endinterface

    class VifGetter;
      virtual top_se_if vif;
      int calls;

      function new(virtual top_se_if v);
        this.vif = v;
        this.calls = 0;
      endfunction

      function virtual top_se_if get_vif();
        calls = calls + 1;
        return vif;
      endfunction
    endclass

    module top;
      top_se_if u_top();

      initial begin
        VifGetter g;
        logic [79:0] r_wide;
        logic [15:0] r_leaf;
        int sz;
        bit hit_yes, hit_no;
        g = new(u_top);

        // 1. Blocking write through nested sub-interface -> 1 call
        g.get_vif().u_sub.wide_data = 80'h1234_5678_9abc_def0_cafe;
        if (g.calls != 1) $display("FAIL1 calls=%0d", g.calls);

        // 2. Read through nested sub-interface -> 1 call (total 2)
        r_wide = g.get_vif().u_sub.wide_data;
        if (g.calls != 2) $display("FAIL2 calls=%0d", g.calls);

        // 3. Method stmt push_back on VIF queue -> 1 call (total 3)
        g.get_vif().tag.push_back(42);
        if (g.calls != 3) $display("FAIL3 calls=%0d", g.calls);

        // 4. Method expr size() on VIF queue -> 1 call (total 4)
        sz = g.get_vif().tag.size();
        if (g.calls != 4) $display("FAIL4 calls=%0d", g.calls);

        // 5. `inside` on VIF queue -> 1 call each (total 5, 6)
        hit_yes = (42 inside { g.get_vif().tag });
        if (g.calls != 5) $display("FAIL5 calls=%0d", g.calls);
        hit_no = (99 inside { g.get_vif().tag });
        if (g.calls != 6) $display("FAIL6 calls=%0d", g.calls);

        // 6. Depth-2 write & read (`u_mid.u_leaf.sig`) -> 1 call each (total 7, 8)
        g.get_vif().u_mid.u_leaf.sig = 16'hBEEF;
        if (g.calls != 7) $display("FAIL7 calls=%0d", g.calls);
        r_leaf = g.get_vif().u_mid.u_leaf.sig;
        if (g.calls != 8) $display("FAIL8 calls=%0d", g.calls);

        $display("ONCE calls=%0d wide=%0h sz=%0d hit=%0d/%0d leaf=%0h",
                 g.calls, r_wide, sz, hit_yes, hit_no, r_leaf);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("vif_single_eval.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "ONCE calls=8 wide=123456789abcdef0cafe sz=1 hit=1/0 leaf=beef\n");
}

}  // namespace
