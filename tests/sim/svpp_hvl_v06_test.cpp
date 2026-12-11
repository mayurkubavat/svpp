#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

svpp::Result<svpp::sim::RunResult> CompileAndRun(const std::string& src,
                                                 svpp::sim::RunOptions opts = {}) {
  auto design = svpp::frontend::CompileString("hvl_test.sv", src);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design, std::move(opts));
  return kernel.Run();
}

TEST(SvppHvlTest, SuperNewAndSuperMethodDispatch) {
  constexpr const char* kSrc = R"sv(
    class Base;
      int base_v;
      function new(int v);
        this.base_v = v;
      endfunction
      virtual function int score();
        return this.base_v * 2;
      endfunction
    endclass

    class Derived extends Base;
      int bonus;
      function new(int v, int b);
        super.new(v);
        this.bonus = b;
      endfunction
      virtual function int score();
        return super.score() + this.bonus;
      endfunction
    endclass

    module top;
      initial begin
        Derived d;
        Base b;
        d = new(10, 7);
        b = d;
        $display("d=%0d b=%0d base_v=%0d", d.score(), b.score(), d.base_v);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "d=27 b=27 base_v=10\n");
}

TEST(SvppHvlTest, ParameterizedClassesAndExternMethods) {
  constexpr const char* kSrc = R"sv(
    class Box #(type T = logic [7:0], int SCALE = 2);
      T item;
      extern function new(T init_v);
      extern function int scaled();
    endclass

    function Box::new(T init_v);
      this.item = init_v;
    endfunction

    function int Box::scaled();
      return this.item * SCALE;
    endfunction

    module top;
      Box #(logic [7:0], 3) b_u8;
      Box #(int, 5) b_i32;
      initial begin
        b_u8 = new(8'd12);
        b_i32 = new(100);
        $display("u8=%0d i32=%0d", b_u8.scaled(), b_i32.scaled());
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "u8=36 i32=500\n");
}

TEST(SvppHvlTest, CheckedDollarCastClassAndEnum) {
  constexpr const char* kSrc = R"sv(
    class Animal;
      int id;
      function new(int i);
        this.id = i;
      endfunction
    endclass

    class Dog extends Animal;
      function new(int i);
        super.new(i);
      endfunction
    endclass

    class Cat extends Animal;
      function new(int i);
        super.new(i);
      endfunction
    endclass

    module top;
      typedef enum logic [2:0] { RED = 3'd1, GREEN = 3'd3, BLUE = 3'd6 } color_e;
      color_e c;
      initial begin
        Animal a_dog, a_cat;
        Dog d;
        Cat ct;
        int ok1, ok2, ok3, ok4, ok5;
        d = new(42);
        a_dog = d;
        ct = new(99);
        a_cat = ct;
        d = null;
        ok1 = $cast(d, a_dog);
        ok2 = $cast(d, a_cat);
        ok3 = $cast(d, null);
        ok4 = $cast(c, 3'd3);
        ok5 = $cast(c, 3'd5);
        $display("ok=%0d,%0d,%0d,%0d,%0d c=%0d", ok1, ok2, ok3, ok4, ok5, c);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "ok=1,0,1,1,0 c=3\n");

  // Task form of `$cast` must raise a runtime error on mismatch.
  constexpr const char* kBadCastSrc = R"sv(
    class A; endclass
    class B extends A; endclass
    class C extends A; endclass
    module top;
      initial begin
        A a;
        B b;
        C c;
        c = new();
        a = c;
        $cast(b, a);
        $finish;
      end
    endmodule
  )sv";
  const auto bad = CompileAndRun(kBadCastSrc);
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(bad.error().code, svpp::ErrorCode::kRuntime);
}

TEST(SvppHvlTest, ClockingBlockPositiveInputAndOutputSkews) {
  constexpr const char* kSrc = R"sv(
    module top;
      logic clk = 0;
      logic [7:0] din = 8'h11;
      logic [7:0] dout = 8'h00;

      always #5 clk = ~clk;

      clocking cb @(posedge clk);
        default input #2 output #3;
        input din;
        output dout;
      endclocking

      initial begin
        // At t=3 din changes to 0x22; at t=4 din changes to 0x33.
        // Posedge clk at t=5 samples with input #2 -> value at t=3 (0x22)!
        #3 din = 8'h22;
        #1 din = 8'h33;
      end

      initial begin
        @(posedge clk); // t=5
        $display("t=%0t sampled=%0h cur=%0h", $time, cb.din, din);
        cb.dout <= 8'hA5; // output #3 -> commits at t=8
        #2; // t=7: dout should still be 0x00
        $display("t=%0t dout_before=%0h", $time, dout);
        #2; // t=9: dout should now be 0xA5
        $display("t=%0t dout_after=%0h", $time, dout);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "t=5 sampled=22 cur=33\n"
            "t=7 dout_before=0\n"
            "t=9 dout_after=a5\n");
}

TEST(SvppHvlTest, EnumMethodsComplete) {
  constexpr const char* kSrc = R"sv(
    module top;
      typedef enum logic [3:0] {
        IDLE = 4'd0,
        RUN  = 4'd2,
        WAIT = 4'd5,
        DONE = 4'd9
      } state_e;

      state_e st;
      initial begin
        st = st.first();
        $display("first=%0d:%s num=%0d last=%0d", st, st.name(), st.num(), st.last());
        st = st.next();
        $display("next1=%0d:%s", st, st.name());
        st = st.next(2);
        $display("next2=%0d:%s", st, st.name());
        st = st.next(); // wraps DONE -> IDLE
        $display("wrap_next=%0d:%s", st, st.name());
        st = st.prev(); // wraps IDLE -> DONE
        $display("wrap_prev=%0d:%s", st, st.name());
        st = st.prev(2); // DONE -> RUN
        $display("prev2=%0d:%s", st, st.name());
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "first=0:IDLE num=4 last=9\n"
            "next1=2:RUN\n"
            "next2=9:DONE\n"
            "wrap_next=0:IDLE\n"
            "wrap_prev=9:DONE\n"
            "prev2=2:RUN\n");
}

TEST(SvppHvlTest, DisableNamedBlockAndLoops) {
  constexpr const char* kSrc = R"sv(
    module top;
      initial begin
        automatic int sum = 0;
        begin : outer_search
          for (int i = 1; i <= 10; i++) begin
            sum = sum + i;
            if (i == 4) begin
              disable outer_search;
            end
          end
          sum = 999; // must be skipped by disable
        end
        $display("sum=%0d", sum);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "sum=10\n");
}

TEST(SvppHvlTest, ProcessSelfFineGrainedControl) {
  constexpr const char* kSrc = R"sv(
    module top;
      process p_worker;
      process p_killer;
      int ticks = 0;
      int done_flag = 0;

      initial begin
        fork
          begin
            p_worker = process::self();
            #5 ticks = ticks + 1;
            #5 ticks = ticks + 1;
            done_flag = 1;
          end
          begin
            p_killer = process::self();
            #100;
          end
        join_none

        #1;
        $display("s_wait=%0d", p_worker.status() == process::WAITING);
        p_worker.suspend();
        $display("s_susp=%0d", p_worker.status() == process::SUSPENDED);
        p_killer.kill();
        $display("s_kill=%0d", p_killer.status() == process::KILLED);
        p_worker.resume();
        p_worker.await();
        $display("after_await ticks=%0d done=%0d fin=%0d", ticks, done_flag,
                 p_worker.status() == process::FINISHED);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "s_wait=1\n"
            "s_susp=1\n"
            "s_kill=1\n"
            "after_await ticks=2 done=1 fin=1\n");
}

TEST(SvppHvlTest, FileIoSystemTasksAndReadmem) {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_hvl_fio_test";
  std::filesystem::create_directories(tmp_dir);
  {
    std::ofstream hex_f(tmp_dir / "init_hex.mem");
    hex_f << "AA\n55\nF0\n";
    std::ofstream bin_f(tmp_dir / "init_bin.mem");
    bin_f << "10101010\n01010101\n";
  }

  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] hmem [0:2];
      logic [7:0] bmem [0:1];
      string line1;
      string tag;
      initial begin
        int fd;
        int n;
        int dec_v;
        logic [15:0] hex_v;

        fd = $fopen("io_out.txt", "w");
        $fdisplay(fd, "hello svl");
        $fwrite(fd, "item %0d %0h\n", 42, 16'hBEEF);
        $fclose(fd);

        fd = $fopen("io_out.txt", "r");
        n = $fgets(line1, fd);
        n = $fscanf(fd, "%s %d %h", tag, dec_v, hex_v);
        $display("fgets_ok=%0d scanf_n=%0d tag=%s dec=%0d hex=%0h eof0=%0d",
                 line1 == "hello svl\n", n, tag, dec_v, hex_v, $feof(fd));
        n = $fgets(line1, fd); // consume trailing newline
        n = $fgets(line1, fd); // hit EOF (returns 0)
        $display("eof1=%0d rem=%0d", $feof(fd), n);
        $fclose(fd);

        $readmemh("init_hex.mem", hmem);
        $readmemb("init_bin.mem", bmem);
        $display("mem=%0h,%0h,%0h bin=%0h,%0h", hmem[0], hmem[1], hmem[2], bmem[0], bmem[1]);
        $finish;
      end
    endmodule
  )sv";

  svpp::sim::RunOptions opts;
  opts.work_dir = tmp_dir;
  const auto res = CompileAndRun(kSrc, opts);
  std::filesystem::remove_all(tmp_dir);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "fgets_ok=1 scanf_n=3 tag=item dec=42 hex=beef eof0=0\n"
            "eof1=1 rem=0\n"
            "mem=aa,55,f0 bin=aa,55\n");
}

}  // namespace
