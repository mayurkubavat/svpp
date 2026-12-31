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
#include "svpp/sim/checkpoint.hpp"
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

TEST(SvppHvlTest, AssocOfFixedArraysModuleLocalAndClass) {
  constexpr std::string_view kSv = R"sv(
    class AaFixedHolder;
      int caa[string][3];
    endclass

    module top;
      int aa[string][4];
      int aa_nz[string][1:4];
      int aa_desc[int][3:0];
      logic [7:0] aa4[string][2];
      logic [7:0] aa4_copy[string][2];

      initial begin
        automatic int laa[string][3];
        automatic AaFixedHolder h = new();
        int miss_val;
        int miss_sz;
        logic [7:0] u_val;
        logic [7:0] m_val;
        logic [7:0] cp_u;
        logic [7:0] cp_oob;

        aa["k"][2] = 42;
        miss_val = aa["missing"][2];
        miss_sz = aa["missing"].size();

        aa_nz["a"][1] = 11;
        aa_nz["a"][4] = 44;

        aa_desc[7][3] = 33;
        aa_desc[7][0] = 99;
        aa_desc[8] = aa_desc[7];
        aa_desc[8][3] = 77;

        aa4["x"][0] = 8'hA5;
        u_val = aa4["x"][1];
        m_val = aa4["none"][0];
        aa4_copy = aa4;
        aa4_copy["x"][0] = 8'h11;
        aa4["y"] = aa4["x"];
        aa4["y"][0] = 8'h22;
        aa4["z"] = '{8'h11, 8'h22};
        cp_u = aa4_copy["x"][1];
        cp_oob = aa4["y"][99];

        laa["loc"][1] = 55;
        h.caa["cls"][2] = 88;

        $display("AA ex=%0d/%0d sz=%0d/%0d v=%0d/%0d/%0d nz=%0d/%0d/%0d",
                 aa.exists("k"), aa.exists("missing"), aa["k"].size(), miss_sz,
                 aa["k"][0], aa["k"][2], miss_val,
                 aa_nz["a"].size(), aa_nz["a"][1], aa_nz["a"][4]);
        $display("AA2 desc=%0d/%0d/%0d 4s=%0h/%b/%b loc=%0d/%0d cls=%0d/%0d",
                 aa_desc[7].size(), aa_desc[7][3], aa_desc[7][0],
                 aa4["x"][0], (u_val === 8'hxx), (m_val === 8'hxx),
                 laa["loc"].size(), laa["loc"][1],
                 h.caa["cls"].size(), h.caa["cls"][2]);
        $display("AA3 iso=%0d/%0d 4scp=%0h/%0h/%0h/%b/%b/%0h/%b",
                 aa_desc[7][3], aa_desc[8][3],
                 aa4["x"][0], aa4["y"][0], aa4_copy["x"][0],
                 (cp_u === 8'hxx), (cp_oob === 8'hxx),
                 aa4["z"][1], (aa4["z"][99] === 8'hxx));
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("assoc_fixed_arr.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "AA ex=1/0 sz=4/4 v=0/42/0 nz=4/11/44\n"
            "AA2 desc=4/33/99 4s=a5/1/1 loc=3/55 cls=3/88\n"
            "AA3 iso=33/77 4scp=a5/22/11/1/1/22/1\n");
}

TEST(SvppHvlTest, NonClassHandleNeverAliasesClassObjectId) {
  constexpr std::string_view kSv = R"sv(
    class Decoy;
      int deleted_hits;
      int x;
      function new();
        deleted_hits = 0;
        x = 777;
      endfunction
      function void delete();
        deleted_hits = deleted_hits + 1;
      endfunction
      function int size();
        return 999;
      endfunction
    endclass

    module top;
      initial begin
        automatic Decoy obj = new();
        automatic int q[$];
        automatic int da[];
        automatic int aa[int];
        automatic string s = "hi";
        int q0;
        int d0;
        int a0;
        da = new[2];
        da[0] = 10;
        da[1] = 20;
        q.push_back(5);
        aa[1] = 30;
        q0 = q.size();
        d0 = da.size();
        a0 = aa.num();
        da.delete();
        q.delete();
        aa.delete();
        $display("GUARD obj=%0d/%0d q=%0d/%0d da=%0d/%0d aa=%0d/%0d slen=%0d",
                 obj.size(), obj.deleted_hits, q0, q.size(), d0, da.size(),
                 a0, aa.num(), s.len());
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("handle_collision_guard.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "GUARD obj=999/0 q=1/0 da=2/0 aa=1/0 slen=2\n");
}

TEST(SvppHvlTest, MultiHopClassMemberEnumName) {
  constexpr std::string_view kSv = R"sv(
    typedef enum int { ST_IDLE = 0, ST_RUN = 1, ST_DONE = 2 } state_e;

    class Leaf;
      state_e e;
      function new(state_e v);
        e = v;
      endfunction
    endclass

    class Mid;
      Leaf c;
      function new(state_e v);
        c = new(v);
      endfunction
      function state_e get_e();
        return c.e;
      endfunction
    endclass

    class Root;
      Mid b;
      function new(state_e v);
        b = new(v);
      endfunction
      function string self_name();
        return this.b.c.e.name();
      endfunction
      function state_e get_e();
        return b.c.e;
      endfunction
    endclass

    module top;
      Root arr[2];
      Root rq[$];

      initial begin
        automatic Root a = new(ST_RUN);
        automatic Root r = new(ST_IDLE);
        automatic int idx = 0;
        arr[0] = new(ST_DONE);
        arr[1] = new(ST_RUN);
        rq.push_back(r);
        $display("ENUM %s %s %s %s %s %s %s",
                 a.b.c.e.name(), a.self_name(), arr[0].b.c.e.name(), rq[0].b.c.e.name(),
                 arr[idx + 1].b.c.e.name(), arr[0].get_e().name(),
                 arr[idx + 1].b.get_e().name());
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("multihop_enum_name.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "ENUM ST_RUN ST_RUN ST_DONE ST_IDLE ST_RUN ST_DONE ST_RUN\n");
}

TEST(SvppHvlTest, PackageGlobalStructAndContainerInit) {
  constexpr std::string_view kSv = R"sv(
    package pkg_init_s11;
      typedef struct {
        int a;
        string name;
      } info_t;

      info_t g_info = '{a: 7, name: "hello"};
      int g_q[$] = '{10, 20, 30};
      int g_da[] = '{4, 5};
      int g_aa[string] = '{"x": 9};
      int g_empty_q[$];
    endpackage

    module top;
      initial begin
        pkg_init_s11::g_empty_q.push_back(77);
        $display("PKG s=%0d/%s q=%0d/%0d da=%0d/%0d aa=%0d eq=%0d/%0d",
                 pkg_init_s11::g_info.a, pkg_init_s11::g_info.name,
                 pkg_init_s11::g_q.size(), pkg_init_s11::g_q[2],
                 pkg_init_s11::g_da.size(), pkg_init_s11::g_da[1],
                 pkg_init_s11::g_aa["x"],
                 pkg_init_s11::g_empty_q.size(), pkg_init_s11::g_empty_q[0]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("pkg_struct_container_init.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "PKG s=7/hello q=3/30 da=2/5 aa=9 eq=1/77\n");
}

TEST(SvppHvlTest, QueueAndDynArraySlicingEveryBaseForm) {
  constexpr std::string_view kSv = R"sv(
    class SliceBox;
      int q[$];
      int da[];
      function new();
        q = '{10, 20, 30, 40};
        da = new[4];
        da[0] = 100;
        da[1] = 200;
        da[2] = 300;
        da[3] = 400;
      endfunction
    endclass

    module top;
      int q2[$][$];
      int aa_desc[int][3:0];

      initial begin
        automatic SliceBox box = new();
        automatic int da[] = '{1, 2, 3, 4, 5};
        automatic logic [7:0] da4[] = '{8'hAA, 8'hBB, 8'hCC};
        automatic int qs[$];
        automatic int das[];
        automatic int oq[$];
        automatic int oda[];
        automatic int nq[$];
        automatic int empty_da[];
        automatic logic [7:0] sl4[];
        automatic logic [1:0] lo_u = 2'd2;
        automatic logic [1:0] hi_u = 2'd3;
        automatic int uq[$];
        automatic int uda[];
        automatic int neg_da[];
        automatic int neg_q[$];
        automatic int d_sub[];
        automatic int d_dol[];
        automatic int d_inv[];
        logic [7:0] sl4_oob;

        qs = box.q[1:2];
        das = da[1:3];
        oq = box.q[2:$];
        oda = box.da[1:$];
        empty_da = da[3:1];
        sl4 = da4[0:1];
        sl4_oob = sl4[99];

        uq = box.q[lo_u:hi_u];
        uda = box.da[lo_u:hi_u];
        neg_da = da[-1:2];
        neg_q = box.q[-1:2];

        aa_desc[7][3] = 30;
        aa_desc[7][2] = 20;
        aa_desc[7][1] = 10;
        aa_desc[7][0] = 5;
        d_sub = aa_desc[7][3:1];
        d_dol = aa_desc[7][2:$];
        d_inv = aa_desc[7][1:3];

        q2[0].push_back(7);
        q2[0].push_back(8);
        q2[0].push_back(9);
        nq = q2[0][1:2];

        $display("SLICE qs=%0d/%0d/%0d das=%0d/%0d/%0d oq=%0d/%0d oda=%0d/%0d nq=%0d/%0d emp=%0d",
                 qs.size(), qs[0], qs[1],
                 das.size(), das[0], das[2],
                 oq.size(), oq[1],
                 oda.size(), oda[2],
                 nq.size(), nq[1],
                 empty_da.size());
        $display("SLICE2 4s=%0d/%0h/%b uq=%0d/%0d/%0d uda=%0d/%0d/%0d neg=%0d/%0d",
                 sl4.size(), sl4[1], (sl4_oob === 8'hxx),
                 uq.size(), uq[0], uq[1],
                 uda.size(), uda[0], uda[1],
                 neg_da.size(), neg_q.size());
        $display("SLICE3 desc=%0d/%0d/%0d dol=%0d/%0d/%0d inv=%0d",
                 d_sub.size(), d_sub[0], d_sub[2],
                 d_dol.size(), d_dol[0], d_dol[2],
                 d_inv.size());
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("queue_dynarray_slicing.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "SLICE qs=2/20/30 das=3/2/4 oq=2/40 oda=3/400 nq=2/9 emp=0\n"
            "SLICE2 4s=2/bb/1 uq=2/30/40 uda=2/300/400 neg=3/3\n"
            "SLICE3 desc=3/30/10 dol=3/20/5 inv=0\n");
}

TEST(SvppHvlTest, NestedHvlIndexingOobDefaultsAndSyncCallHvlKinds) {
  constexpr std::string_view kSv = R"sv(
    class Worker;
      int ctor_sum;

      function new(int q_in[$]);
        int s;
        s = 0;
        for (int i = 0; i < q_in.size(); i++) s = s + q_in[i];
        q_in.push_back(999);
        ctor_sum = s;
      endfunction

      function int sum_da(int da_in[]);
        int s;
        s = 0;
        for (int i = 0; i < da_in.size(); i++) s = s + da_in[i];
        da_in[0] = 888;
        return s;
      endfunction

      function bit check_4s_q(logic [7:0] q_in[$]);
        q_in = {q_in, 8'h33};
        return (q_in[2] === 8'h33) && (q_in[99] === 8'hxx);
      endfunction

      task check_4s_task(logic [7:0] q_in[$], output bit ok);
        ok = (q_in[1] === 8'h22) && (q_in[99] === 8'hxx);
      endtask
    endclass

    module top;
      string qs[$][$];
      logic [7:0] dq[][$];

      function automatic bit fn_check_4s(logic [7:0] da_in[]);
        return (da_in[0] === 8'h11) && (da_in[99] === 8'hxx);
      endfunction

      task automatic tsk_check_4s(logic [7:0] q_in[$], output bit ok);
        ok = (q_in[0] === 8'h11) && (q_in[99] === 8'hxx);
      endtask

      initial begin
        automatic int src_da[] = '{3, 4, 5};
        automatic int src_q[$] = '{10, 20};
        automatic Worker w = new(src_da);
        int s_da;
        string s_oob;
        logic [7:0] b_oob;
        bit ok_fn;
        bit ok_m;
        bit ok_mt;
        bit ok_t;

        s_da = w.sum_da(src_q);
        s_oob = qs[0][1];
        b_oob = dq[0][2];
        ok_fn = fn_check_4s('{8'h11, 8'h22});
        ok_m = w.check_4s_q('{8'h11, 8'h22});
        w.check_4s_task('{8'h11, 8'h22}, ok_mt);
        tsk_check_4s('{8'h11, 8'h22}, ok_t);

        $display("SYNC ctor=%0d/%0d sum=%0d/%0d oob_s=%0d oob_x=%0b f4=%0b/%0b/%0b/%0b",
                 w.ctor_sum, src_da.size(), s_da, src_q[0], s_oob.len(), (b_oob === 8'hxx),
                 ok_fn, ok_m, ok_mt, ok_t);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("nested_hvl_and_sync_kinds.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "SYNC ctor=12/3 sum=30/10 oob_s=0 oob_x=1 f4=1/1/1/1\n");
}

TEST(SvppHvlTest, RefBoundUninitializedStructContainersLazyAlloc) {
  constexpr std::string_view kSv = R"sv(
    package pkg_ref_s11;
      int g_q[$];
      int g_aa[string];
    endpackage

    typedef struct {
      int q[$];
      int aa[string];
    } ref_box_t;

    module top;
      ref_box_t b_fn;
      ref_box_t b_tsk;

      function automatic void fill_q_fn(ref int rq[$]);
        rq.push_back(11);
        rq.push_back(22);
      endfunction

      function automatic void fill_aa_fn(ref int raa[string]);
        raa["k"] = 33;
      endfunction

      task automatic fill_both_task(ref int rq[$], ref int raa[string]);
        rq.push_back(44);
        raa["t"] = 55;
      endtask

      initial begin
        fill_q_fn(b_fn.q);
        fill_aa_fn(b_fn.aa);
        fill_both_task(b_tsk.q, b_tsk.aa);
        fill_q_fn(pkg_ref_s11::g_q);
        fill_aa_fn(pkg_ref_s11::g_aa);
        $display("REF fn=%0d/%0d/%0d/%0d/%0d tsk=%0d/%0d/%0d/%0d pkg=%0d/%0d/%0d/%0d",
                 b_fn.q.size(), b_fn.q[0], b_fn.q[1],
                 b_fn.aa.exists("k"), b_fn.aa["k"],
                 b_tsk.q.size(), b_tsk.q[0],
                 b_tsk.aa.exists("t"), b_tsk.aa["t"],
                 pkg_ref_s11::g_q.size(), pkg_ref_s11::g_q[1],
                 pkg_ref_s11::g_aa.exists("k"), pkg_ref_s11::g_aa["k"]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("ref_lazy_container_alloc.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "REF fn=2/11/22/1/33 tsk=1/44/1/55 pkg=2/22/1/33\n");
}

TEST(SvppHvlTest, CheckpointV6PreservesAssocFixedMetaAndFourStateContainers) {
  constexpr std::string_view kSv = R"sv(
    class Item;
      int id;
      function new(int v);
        id = v;
      endfunction
    endclass

    module top;
      Item aa[string][2];
      int bb[string][2];
      int bb_copy[string][2];
      logic [7:0] q4[$];
      logic [7:0] da4[];

      initial begin
        automatic Item junk;
        q4.push_back(8'h12);
        da4 = new[2];
        da4[0] = 8'h34;
        da4[1] = 8'h56;
        bb["pre"][0] = 10;
        bb["pre"][1] = 20;
        aa["pre"][0] = new(101);
        #10;
        aa["post"][1] = new(202);
        junk = new(777);
        junk = null;
        bb["post"][0] = 30;
        bb["post"][1] = 40;
        bb_copy = bb;
        bb_copy["post"][0] = 99;
        bb_copy["post2"][1] = 55;
        #10;
        begin
          automatic Item fresh = new(303);
          $display("V6 aa=%0d/%0d/%0d bb=%0d/%0d/%0d/%0d/%0d qx=%0b dax=%0b",
                   aa["pre"][0].id, aa["post"][1].id, fresh.id,
                   bb["post"][0], bb["post"][1], bb_copy["post"][0],
                   bb_copy["post2"][1], bb.exists("post2"),
                   (q4[99] === 8'hxx), (da4[99] === 8'hxx));
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("ckpt_v6_hvl_meta.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const auto ckpt =
      std::filesystem::temp_directory_path() / "svpp_hvl_ckpt_v6_assoc_fixed_4state.ckpt";
  std::error_code ec;
  std::filesystem::remove(ckpt, ec);
  {
    svpp::sim::Kernel k1(*design);
    ASSERT_TRUE(k1.RunUntil(5).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
  }
  const auto meta = svpp::sim::InspectCheckpoint(ckpt);
  ASSERT_TRUE(meta.has_value()) << meta.error().Format();
  EXPECT_EQ(meta->version, 6u);
  {
    svpp::sim::Kernel k2(*design);
    ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
    ASSERT_TRUE(k2.RunUntil(15).has_value());
    const auto gc = k2.CollectGarbage();
    EXPECT_GE(gc.reclaimed_objects, 1u);
    const auto res = k2.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text, "V6 aa=101/202/303 bb=30/40/99/55/0 qx=1 dax=1\n");
  }
  std::filesystem::remove(ckpt, ec);
}

TEST(SvppHvlTest, ClassField3DAssocAssocFixedLazyAllocAndGc) {
  constexpr std::string_view kSv = R"sv(
    class Item;
      int id;
      function new(int v);
        id = v;
      endfunction
    endclass

    class Holder;
      Item m_obj[int][string][4];
      logic [7:0] m_4s[int][string][4];
    endclass

    module top;
      Holder h;
      initial begin
        automatic Item junk;
        h = new();
        h.m_obj[1]["a"][2] = new(42);
        h.m_obj[1]["a"][0] = new(17);
        h.m_4s[1]["a"][2] = 8'h5a;
        h.m_4s[1]["b"][3] = 8'ha5;
        junk = new(999);
        junk = null;
        #10;
        begin
          automatic Item fresh = new(888);
          $display("3D obj=%0d/%0d/%0d null1=%0b b=%0h/%0h ux=%0b ox=%0b mx=%0b",
                   h.m_obj[1]["a"][2].id, h.m_obj[1]["a"][0].id, fresh.id,
                   (h.m_obj[1]["a"][1] == null),
                   h.m_4s[1]["a"][2], h.m_4s[1]["b"][3],
                   (h.m_4s[1]["a"][0] === 8'hxx),
                   (h.m_4s[1]["a"][99] === 8'hxx),
                   (h.m_4s[9]["z"][1] === 8'hxx));
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("class_3d_assoc_fixed_gc.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  ASSERT_TRUE(kernel.RunUntil(5).has_value());
  const auto gc = kernel.CollectGarbage();
  EXPECT_GE(gc.reclaimed_objects, 1u);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "3D obj=42/17/888 null1=1 b=5a/a5 ux=1 ox=1 mx=1\n");
}

TEST(SvppHvlTest, FourStateQueueLiteralOobReturnsX) {
  constexpr std::string_view kSv = R"sv(
    typedef struct {
      logic [7:0] q[$];
    } q4_box_t;

    module top;
      q4_box_t b;
      logic [7:0] qq[$][$];

      initial begin
        automatic logic [7:0] lq[$] = '{8'h11};
        b.q = '{8'h11};
        qq = '{'{8'h22}};
        $display("Q4LIT b=%0h/%0b qq=%0h/%0b lq=%0h/%0b",
                 b.q[0], (b.q[99] === 8'hxx),
                 qq[0][0], (qq[0][99] === 8'hxx),
                 lq[0], (lq[99] === 8'hxx));
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("four_state_queue_lit_oob.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "Q4LIT b=11/1 qq=22/1 lq=11/1\n");
}

}  // namespace
