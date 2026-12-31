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

TEST(SvppHvlTest, FixedUnpackedArrayPassedToQueueAndDynArrayFormals) {
  constexpr const char* kSrc = R"sv(
    module top;
      int a0[4];
      int a1[1:4];
      int adesc[3:0];
      logic [7:0] l4[3];
      string strs[3];

      function int sum_q(int q[$]);
        int s;
        s = q.size() * 1000;
        for (int i = 0; i < q.size(); i++) begin
          s = s + q[i] * (i + 1);
        end
        q[0] = 9999; // pass-by-value must not mutate caller array
        return s;
      endfunction

      function int sum_da(int da[]);
        int s;
        s = da.size() * 1000;
        for (int i = 0; i < da.size(); i++) begin
          s = s + da[i] * (i + 1);
        end
        return s;
      endfunction

      function int check_4s(logic [7:0] q[$]);
        return (q.size() == 3) && (q[0] === 8'hA5) && (q[1] === 8'b10xx_0101) && (q[2] === 8'bz1z0_1100);
      endfunction

      function string join_strs(string q[$]);
        return {q[0], "-", q[1], "-", q[2]};
      endfunction

      function void bump_da_inout(inout int da[]);
        for (int i = 0; i < da.size(); i++) begin
          da[i] = da[i] + 100;
        end
      endfunction

      function void swap_desc_inout(inout int q[$]);
        int tmp;
        tmp = q[0];
        q[0] = q[3];
        q[3] = tmp;
      endfunction

      function void mutate_strs_inout(inout string q[$]);
        q[1] = "MID";
      endfunction

      function void sync_void_helper(input int q[$], inout int da[]);
        for (int i = 0; i < da.size() && i < q.size(); i++) begin
          da[i] = da[i] + q[i];
        end
      endfunction

      function int call_sync_void();
        sync_void_helper(a0, a1);
        return a1[1] + a1[4];
      endfunction

      task automatic async_task_check(input int q[$], input int da[], output int out_sum);
        out_sum = q.size() * 100 + q[0] + da.size() * 10 + da[3];
      endtask

      initial begin
        automatic int t_sum = 0;
        automatic int sv_res = 0;
        a0[0] = 1; a0[1] = 2; a0[2] = 3; a0[3] = 4;
        a1[1] = 10; a1[2] = 20; a1[3] = 30; a1[4] = 40;
        adesc[3] = 5; adesc[2] = 6; adesc[1] = 7; adesc[0] = 8;
        l4[0] = 8'hA5; l4[1] = 8'b10xx_0101; l4[2] = 8'bz1z0_1100;
        strs[0] = "al"; strs[1] = "be"; strs[2] = "ga";

        $display("q0=%0d a0_0=%0d q1=%0d qd=%0d",
                 sum_q(a0), a0[0], sum_q(a1), sum_q(adesc));
        $display("da0=%0d da1=%0d dad=%0d",
                 sum_da(a0), sum_da(a1), sum_da(adesc));
        $display("fs=%0d str=%s", check_4s(l4), join_strs(strs));

        async_task_check(a0, adesc, t_sum);
        $display("task=%0d", t_sum);

        bump_da_inout(a0);
        swap_desc_inout(adesc);
        mutate_strs_inout(strs);
        sv_res = call_sync_void();
        $display("inout_a0=%0d,%0d inout_desc=%0d,%0d inout_str=%s sync=%0d",
                 a0[0], a0[3], adesc[3], adesc[0], join_strs(strs), sv_res);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // q0: 4000 + 1*1 + 2*2 + 3*3 + 4*4 = 4030; a0[0] stays 1
  // q1: 4000 + 10*1 + 20*2 + 30*3 + 40*4 = 4300
  // qd: left-to-right [5,6,7,8] -> 4000 + 5*1 + 6*2 + 7*3 + 8*4 = 4070
  // task: 4*100 + 1 + 4*10 + 8 = 449
  // bump_da_inout(a0) -> [101,102,103,104]
  // swap_desc_inout(adesc) -> [8,6,7,5] so adesc[3]=8, adesc[0]=5
  // call_sync_void -> a1 becomes [111,122,133,144], a1[1]+a1[4] = 255
  EXPECT_EQ(res->stdout_text,
            "q0=4030 a0_0=1 q1=4300 qd=4070\n"
            "da0=4030 da1=4300 dad=4070\n"
            "fs=1 str=al-be-ga\n"
            "task=449\n"
            "inout_a0=101,104 inout_desc=8,5 inout_str=al-MID-ga sync=255\n");
}

TEST(SvppHvlTest, FixedUnpackedMultiDimArrayPassedToNestedFormals) {
  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] mat[2][3];
      int m_nz[1:2][3:1];

      function int sum_2d_da(logic [7:0] m[][]);
        int s;
        int ok4;
        ok4 = (m.size() == 2) && (m[0].size() == 3) && (m[1].size() == 3) &&
              (m[1][2] === 8'b1x0z_1010);
        s = ok4 * 10000 + m[0][0] + m[0][1] + m[0][2] + m[1][0] + m[1][1];
        return s;
      endfunction

      function int sum_2d_q(logic [7:0] m[$][$]);
        return m.size() * 1000 + m[0].size() * 100 + m[0][0] + m[0][2] + m[1][1];
      endfunction

      function int sum_row_q(int r[$]);
        return r.size() * 100 + r[0] * 10 + r[2];
      endfunction

      function void inc_2d_inout(inout int m[][]);
        for (int r = 0; r < m.size(); r++) begin
          for (int c = 0; c < m[r].size(); c++) begin
            m[r][c] = m[r][c] + 100;
          end
        end
      endfunction

      initial begin
        automatic int dyn_idx = 2;
        mat[0][0] = 8'd1; mat[0][1] = 8'd2; mat[0][2] = 8'd3;
        mat[1][0] = 8'd4; mat[1][1] = 8'd5; mat[1][2] = 8'b1x0z_1010;

        m_nz[1][3] = 1; m_nz[1][2] = 2; m_nz[1][1] = 3;
        m_nz[2][3] = 4; m_nz[2][2] = 5; m_nz[2][1] = 6;

        $display("da2=%0d q2=%0d row1=%0d row2=%0d",
                 sum_2d_da(mat), sum_2d_q(mat), sum_row_q(m_nz[1]), sum_row_q(m_nz[dyn_idx]));
        inc_2d_inout(m_nz);
        $display("after=%0d,%0d,%0d,%0d",
                 m_nz[1][3], m_nz[1][1], m_nz[2][3], m_nz[2][1]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // da2: 10000 + 1+2+3+4+5 = 10015
  // q2: 2*1000 + 3*100 + 1+3+5 = 2309
  // row1: m_nz[1] = [1,2,3] -> 300 + 10 + 3 = 313
  // row2: m_nz[2] = [4,5,6] -> 300 + 40 + 6 = 346
  EXPECT_EQ(res->stdout_text,
            "da2=10015 q2=2309 row1=313 row2=346\n"
            "after=101,103,104,106\n");
}

TEST(SvppHvlTest, NestedFixedArrayCollectionLiteralsPreserveDimsAndKinds) {
  constexpr const char* kSrc = R"sv(
    typedef struct packed {
      logic [7:0] hi;
      logic [7:0] lo;
    } pair_t;

    class GridHolder;
      logic [7:0] grid[2][3];
      int cube[2][2][2];
      int q_of_fixed[$][3];
      int fixed_of_q[2][$];
      string str_grid[2][2];
      pair_t struct_grid[2][2];
      int rep_grid[2][3];

      function void init();
        grid = '{ '{8'h11, 8'h22, 8'h33}, '{8'h44, 8'h55, 8'h66} };
        cube = '{ '{ '{1, 2}, '{3, 4} }, '{ '{5, 6}, '{7, 8} } };
        q_of_fixed = '{ '{10, 20, 30}, '{40, 50, 60} };
        fixed_of_q = '{ '{1, 2}, '{3, 4, 5} };
        fixed_of_q[0].push_back(99);
        str_grid = '{ '{"aa", "bb"}, '{"cc", "dd"} };
        struct_grid = '{ '{ '{8'h01, 8'h02}, '{8'h03, 8'h04} },
                         '{ '{8'h05, 8'h06}, '{8'h07, 8'h08} } };
        rep_grid = '{ 2{ '{3{7}} } };
      endfunction

      function void overwrite_rows();
        grid[1] = '{8'hAA, 8'hBB, 8'hCC};
        cube[0] = '{ '{91, 92}, '{93, 94} };
        rep_grid = '{ default: '{ default: 9 } };
      endfunction
    endclass

    module top;
      initial begin
        automatic GridHolder g = new();
        g.init();
        $display("grid=%0h,%0h,%0h,%0h cube=%0d,%0d",
                 g.grid[0][0], g.grid[0][2], g.grid[1][0], g.grid[1][2],
                 g.cube[0][1][1], g.cube[1][1][0]);
        $display("qof=%0d:%0d,%0d foq=%0d:%0d,%0d",
                 g.q_of_fixed.size(), g.q_of_fixed[0][1], g.q_of_fixed[1][2],
                 g.fixed_of_q[0].size(), g.fixed_of_q[0][2], g.fixed_of_q[1][2]);
        $display("str=%s,%s st=%0h,%0h rep=%0d,%0d",
                 g.str_grid[0][1], g.str_grid[1][0],
                 g.struct_grid[0][1], g.struct_grid[1][1],
                 g.rep_grid[0][2], g.rep_grid[1][0]);
        g.overwrite_rows();
        $display("ow=%0h,%0h cube0=%0d,%0d rep=%0d",
                 g.grid[1][0], g.grid[1][2], g.cube[0][0][0], g.cube[0][1][1], g.rep_grid[1][2]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "grid=11,33,44,66 cube=4,7\n"
            "qof=2:20,60 foq=3:99,5\n"
            "str=bb,cc st=304,708 rep=7,7\n"
            "ow=aa,cc cube0=91,94 rep=9\n");
}

TEST(SvppHvlTest, NestedPatternLiteralsAsDirectCallArgsAndForwardSubprogram) {
  constexpr const char* kSrc = R"sv(
    module top;
      typedef int row3_t[3];
      int fwd_arr[4];

      function int call_forward();
        return sum_later(fwd_arr);
      endfunction

      function int sum_later(int q[$]);
        int s;
        s = q.size() * 100;
        for (int i = 0; i < q.size(); i++) begin
          s = s + q[i];
        end
        return s;
      endfunction

      function int sum_nested_da(int m[][]);
        return m.size() * 1000 + m[0].size() * 100 + m[0][1] + m[1][2];
      endfunction

      function int sum_nested_q(int m[$][$]);
        return m.size() * 1000 + m[1].size() * 100 + m[0][0] + m[1][1];
      endfunction

      function int sum_row(int r[]);
        return r.size() * 100 + r[0] + r[1] + r[2];
      endfunction

      initial begin
        fwd_arr[0] = 2; fwd_arr[1] = 4; fwd_arr[2] = 6; fwd_arr[3] = 8;
        $display("fwd=%0d da=%0d q=%0d td=%0d",
                 call_forward(),
                 sum_nested_da('{ '{1, 2, 3}, '{4, 5, 6} }),
                 sum_nested_q('{ '{10, 20}, '{30, 40, 50} }),
                 sum_row(row3_t'{10, 20, 30}));
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // fwd: 400 + 2+4+6+8 = 420
  // da: 2000 + 300 + 2 + 6 = 2308
  // q: 2000 + 300 + 10 + 40 = 2350
  // td: 300 + 10 + 20 + 30 = 360
  EXPECT_EQ(res->stdout_text, "fwd=420 da=2308 q=2350 td=360\n");
}

TEST(SvppHvlTest, PartialIndexSliceAsyncTaskAndSyncInoutOutputWriteback) {
  constexpr const char* kSrc = R"sv(
    class RowHelper;
      task automatic add_row(input int r[$], output int res);
        #1;
        res = r.size() * 100 + r[0] * 10 + r[2];
      endtask
    endclass

    module top;
      int m_nz[1:2][3:1];

      function int sync_bump_row_inout(inout int r[$]);
        int s;
        s = r.size() * 100 + r[0] * 10 + r[2];
        for (int i = 0; i < r.size(); i++) begin
          r[i] = r[i] + 10;
        end
        return s;
      endfunction

      function int sync_fill_row_out(output int r[]);
        r = '{71, 72, 73};
        return r.size();
      endfunction

      task automatic async_row_io(input int r_in[$], inout int r_io[], output int r_out[$],
                                  output int in_res);
        #1;
        in_res = r_in.size() * 100 + r_in[0] * 10 + r_in[2];
        for (int i = 0; i < r_io.size(); i++) begin
          r_io[i] = r_io[i] + 20;
        end
        r_out = '{81, 82, 83};
      endtask

      initial begin
        automatic int dyn1 = 1;
        automatic int dyn2 = 2;
        automatic int r_sync1 = 0;
        automatic int r_sync2 = 0;
        automatic int r_out_sz = 0;
        automatic int r_async = 0;
        automatic int r_cls = 0;
        automatic RowHelper rh = new();

        m_nz[1][3] = 1; m_nz[1][2] = 2; m_nz[1][1] = 3;
        m_nz[2][3] = 4; m_nz[2][2] = 5; m_nz[2][1] = 6;

        r_sync1 = sync_bump_row_inout(m_nz[1]);
        r_sync2 = sync_bump_row_inout(m_nz[dyn2]);
        $display("sync_io=%0d,%0d m1=%0d,%0d m2=%0d,%0d",
                 r_sync1, r_sync2, m_nz[1][3], m_nz[1][1], m_nz[2][3], m_nz[2][1]);

        r_out_sz = sync_fill_row_out(m_nz[dyn1]);
        $display("sync_out=%0d m1=%0d,%0d,%0d",
                 r_out_sz, m_nz[1][3], m_nz[1][2], m_nz[1][1]);

        async_row_io(m_nz[dyn2], m_nz[dyn2], m_nz[1], r_async);
        $display("async=%0d m1=%0d,%0d m2=%0d,%0d",
                 r_async, m_nz[1][3], m_nz[1][1], m_nz[2][3], m_nz[2][1]);

        rh.add_row(m_nz[dyn2], r_cls);
        $display("cls=%0d", r_cls);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "sync_io=313,346 m1=11,13 m2=14,16\n"
            "sync_out=3 m1=71,72,73\n"
            "async=456 m1=81,83 m2=34,36\n"
            "cls=676\n");
}

TEST(SvppHvlTest, FourStateLargeFixedArrayToTwoStateFormalAndOutputOnlyFormal) {
  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] small4s[4];
      logic [7:0] big4s[1100];
      int out_arr[4];

      function int check_2s_da(bit [7:0] da[]);
        int ok;
        ok = (da.size() == 4) && !$isunknown(da[0]) && !$isunknown(da[1]) &&
             (da[0] === 8'hA5) && (da[1] === 8'b1000_0101) && (da[2] === 8'b0100_1100);
        return ok;
      endfunction

      function int check_big_2s_q(bit [7:0] q[$]);
        int ok;
        ok = (q.size() == 1100) && !$isunknown(q[0]) && !$isunknown(q[500]) &&
             !$isunknown(q[1099]) && (q[0] === 8'b1000_0101) && (q[500] === 8'b0000_1111) &&
             (q[1099] === 8'h5A);
        return ok;
      endfunction

      task automatic async_big_2s(input bit [7:0] da[], output int ok_out);
        #1;
        ok_out = (da.size() == 1100) && !$isunknown(da[0]) && !$isunknown(da[500]) &&
                 (da[0] === 8'b1000_0101) && (da[500] === 8'b0000_1111) && (da[1099] === 8'h5A);
      endtask

      function int sync_fill_out_q(output int q[$]);
        q = '{10, 20, 30, 40};
        return q.size();
      endfunction

      task automatic async_fill_out_da(output int da[]);
        #1;
        da = '{50, 60, 70, 80};
      endtask

      initial begin
        automatic int ok_async = 0;
        automatic int sz_out = 0;
        small4s[0] = 8'hA5;
        small4s[1] = 8'b10xx_0101;
        small4s[2] = 8'bz1z0_1100;
        small4s[3] = 8'bxxxx_xxxx;

        big4s[0] = 8'b10xx_0101;
        big4s[500] = 8'bzzzz_1111;
        big4s[1099] = 8'h5A;

        async_big_2s(big4s, ok_async);
        $display("small=%0d big=%0d async_big=%0d",
                 check_2s_da(small4s), check_big_2s_q(big4s), ok_async);

        sz_out = sync_fill_out_q(out_arr);
        $display("sync_out=%0d:%0d,%0d", sz_out, out_arr[0], out_arr[3]);
        async_fill_out_da(out_arr);
        $display("async_out=%0d,%0d", out_arr[0], out_arr[3]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "small=1 big=1 async_big=1\n"
            "sync_out=4:10,40\n"
            "async_out=50,80\n");
}

TEST(SvppHvlTest, KeyedNestedFixedArrayPatternWithoutDefaultZeroInitsInnerRows) {
  constexpr const char* kSrc = R"sv(
    class SparseGrid;
      int grid[2][3];
      int cube[2][2][2];

      function void init_sparse();
        grid = '{0: '{1, 2, 3}};
        cube = '{1: '{1: '{7, 8}}};
      endfunction
    endclass

    module top;
      initial begin
        automatic SparseGrid sg = new();
        sg.init_sparse();
        $display("r0=%0d,%0d,%0d r1_sz=%0d r1=%0d,%0d,%0d",
                 sg.grid[0][0], sg.grid[0][1], sg.grid[0][2],
                 sg.grid[1].size(), sg.grid[1][0], sg.grid[1][1], sg.grid[1][2]);
        sg.grid[1][2] = 42;
        sg.cube[0][1][0] = 99;
        $display("wr=%0d cube0_sz=%0d cube0=%0d,%0d cube1=%0d,%0d",
                 sg.grid[1][2], sg.cube[0][1].size(),
                 sg.cube[0][1][0], sg.cube[0][1][1],
                 sg.cube[1][0][0], sg.cube[1][1][1]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "r0=1,2,3 r1_sz=3 r1=0,0,0\n"
            "wr=42 cube0_sz=2 cube0=99,0 cube1=0,8\n");
}

TEST(SvppHvlTest, OopMethodVifAndCtorFixedArrayAndCrossContainerMarshaling) {
  constexpr const char* kSrc = R"sv(
    interface arr_vif_if;
      function automatic int sum_q(int q[$]);
        int s;
        s = q.size() * 100;
        for (int i = 0; i < q.size(); i++) begin
          s = s + q[i];
        end
        return s;
      endfunction

      function automatic int bump_inout_da(inout int da[]);
        int s;
        s = 0;
        for (int i = 0; i < da.size(); i++) begin
          da[i] = da[i] + 10;
          s = s + da[i];
        end
        return s;
      endfunction
    endinterface

    class ArrWorker;
      int ctor_sum;

      function new(int da[], int row_q[$]);
        int s;
        s = da.size() * 100 + row_q.size() * 10;
        for (int i = 0; i < da.size(); i++) begin
          s = s + da[i];
        end
        for (int i = 0; i < row_q.size(); i++) begin
          s = s + row_q[i];
        end
        ctor_sum = s;
      endfunction

      function int sum_q(int q[$]);
        int s;
        s = q.size() * 100;
        for (int i = 0; i < q.size(); i++) begin
          s = s + q[i];
        end
        return s;
      endfunction

      function int sum_da(int da[]);
        int s;
        s = da.size() * 100;
        for (int i = 0; i < da.size(); i++) begin
          s = s + da[i];
        end
        return s;
      endfunction

      function int sum_2d(int m[][]);
        int s;
        s = m.size() * 1000;
        for (int r = 0; r < m.size(); r++) begin
          for (int c = 0; c < m[r].size(); c++) begin
            s = s + m[r][c];
          end
        end
        return s;
      endfunction

      function int bump_row_inout(inout int q[$]);
        int s;
        s = 0;
        for (int i = 0; i < q.size(); i++) begin
          q[i] = q[i] + 20;
          s = s + q[i];
        end
        return s;
      endfunction

      function int fill_row_out(output int da[]);
        da = '{91, 92, 93};
        return da.size();
      endfunction
    endclass

    module top;
      arr_vif_if u_if();
      virtual arr_vif_if vif;
      int a0[4];
      int m_nz[1:2][3:1];

      initial begin
        automatic int dyn = 2;
        automatic int q_src[$];
        automatic int da_src[];
        automatic ArrWorker w1;
        automatic ArrWorker w2;
        automatic int r_io = 0;
        automatic int r_out = 0;
        automatic int v_sum = 0;
        automatic int v_io = 0;

        vif = u_if;
        a0[0] = 1; a0[1] = 2; a0[2] = 3; a0[3] = 4;
        m_nz[1][3] = 1; m_nz[1][2] = 2; m_nz[1][1] = 3;
        m_nz[2][3] = 4; m_nz[2][2] = 5; m_nz[2][1] = 6;
        q_src = '{10, 20, 30};
        da_src = '{5, 15};

        w1 = new(a0, m_nz[dyn]);
        w2 = new(q_src, da_src);
        $display("ctor=%0d,%0d", w1.ctor_sum, w2.ctor_sum);

        $display("cls=%0d,%0d,%0d,%0d x=%0d,%0d",
                 w1.sum_q(a0), w1.sum_da(m_nz[1]), w1.sum_da(m_nz[dyn]),
                 w1.sum_2d(m_nz), w1.sum_da(q_src), w1.sum_q(da_src));

        r_io = w1.bump_row_inout(m_nz[dyn]);
        r_out = w1.fill_row_out(m_nz[1]);
        $display("io=%0d,%0d m=%0d,%0d,%0d,%0d",
                 r_io, r_out, m_nz[1][3], m_nz[1][1], m_nz[2][3], m_nz[2][1]);

        v_sum = vif.sum_q(a0);
        v_io = vif.bump_inout_da(a0);
        $display("vif=%0d,%0d a0=%0d,%0d", v_sum, v_io, a0[0], a0[3]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "ctor=455,400\n"
            "cls=410,306,315,2021 x=360,220\n"
            "io=75,3 m=91,93,24,26\n"
            "vif=410,50 a0=11,14\n");
}

TEST(SvppHvlTest, OopMethodNestedCollectionLiteralsDirectCall) {
  constexpr const char* kSrc = R"sv(
    typedef struct packed {
      logic [7:0] hi;
      logic [7:0] lo;
    } pair_t;

    class LitConsumer;
      function int sum_2d_da(int m[][]);
        int s;
        s = m.size() * 1000;
        for (int r = 0; r < m.size(); r++) begin
          s = s + m[r].size() * 100;
          for (int c = 0; c < m[r].size(); c++) begin
            s = s + m[r][c];
          end
        end
        return s;
      endfunction

      function int sum_2d_q(int m[$][$]);
        int s;
        s = m.size() * 1000;
        for (int r = 0; r < m.size(); r++) begin
          s = s + m[r].size() * 100;
          for (int c = 0; c < m[r].size(); c++) begin
            s = s + m[r][c];
          end
        end
        return s;
      endfunction

      function int sum_pairs_da(pair_t m[][]);
        int s;
        s = m.size() * 1000;
        for (int r = 0; r < m.size(); r++) begin
          for (int c = 0; c < m[r].size(); c++) begin
            s = s + int'(m[r][c].hi) * 10 + int'(m[r][c].lo);
          end
        end
        return s;
      endfunction

      task automatic task_sum_2d_da(input int m[][], output int out_s);
        int s;
        #1;
        s = m.size() * 1000;
        for (int r = 0; r < m.size(); r++) begin
          s = s + m[r].size() * 100;
          for (int c = 0; c < m[r].size(); c++) begin
            s = s + m[r][c];
          end
        end
        out_s = s;
      endtask

      task automatic task_sum_2d_q(input int m[$][$], output int out_s);
        int s;
        #1;
        s = m.size() * 1000;
        for (int r = 0; r < m.size(); r++) begin
          s = s + m[r].size() * 100;
          for (int c = 0; c < m[r].size(); c++) begin
            s = s + m[r][c];
          end
        end
        out_s = s;
      endtask
    endclass

    module top;
      function int mod_sum_pairs_da(pair_t m[][]);
        int s;
        s = m.size() * 1000;
        for (int r = 0; r < m.size(); r++) begin
          for (int c = 0; c < m[r].size(); c++) begin
            s = s + int'(m[r][c].hi) * 10 + int'(m[r][c].lo);
          end
        end
        return s;
      endfunction

      initial begin
        automatic LitConsumer lc = new();
        automatic int t_da = 0;
        automatic int t_q = 0;

        $display("fn=%0d,%0d,%0d mod=%0d",
                 lc.sum_2d_da('{ '{1, 2, 3}, '{4, 5, 6} }),
                 lc.sum_2d_q('{ '{10, 20}, '{30, 40, 50} }),
                 lc.sum_pairs_da('{ '{ '{8'd1, 8'd2}, '{8'd3, 8'd4} }, '{ '{8'd5, 8'd6} } }),
                 mod_sum_pairs_da('{ '{ '{8'd2, 8'd1}, '{8'd4, 8'd3} } }));

        lc.task_sum_2d_da('{ '{10, 20}, '{30, 40} }, t_da);
        lc.task_sum_2d_q('{ '{1, 2, 3}, '{4, 5} }, t_q);
        $display("task=%0d,%0d", t_da, t_q);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "fn=2621,2650,2102 mod=1064\n"
            "task=2500,2515\n");
}

TEST(SvppHvlTest, SyncVoidOopAndVifMethodCallMarshaling) {
  constexpr const char* kSrc = R"sv(
    interface sync_void_vif_if;
      int last_sum;

      function automatic void record_and_bump_da(input int q[$], inout int da[],
                                                 output int out_q[$]);
        int s;
        s = q.size() * 100;
        for (int i = 0; i < q.size(); i++) begin
          s = s + q[i];
        end
        for (int i = 0; i < da.size(); i++) begin
          da[i] = da[i] + 5;
          s = s + da[i];
        end
        out_q = '{61, 62, 63};
        last_sum = s;
      endfunction
    endinterface

    class SyncVoidWorker;
      int acc;

      function void process_all(input int q[$], inout int da[], output int out_da[]);
        int s;
        s = q.size() * 100 + da.size() * 10;
        for (int i = 0; i < q.size(); i++) begin
          s = s + q[i];
        end
        for (int i = 0; i < da.size(); i++) begin
          da[i] = da[i] + 10;
          s = s + da[i];
        end
        out_da = '{71, 72, 73};
        acc = s;
      endfunction

      function void sum_cross(input int da[], input int q[$]);
        int s;
        s = da.size() * 100 + q.size() * 10;
        for (int i = 0; i < da.size(); i++) begin
          s = s + da[i];
        end
        for (int i = 0; i < q.size(); i++) begin
          s = s + q[i];
        end
        acc = s;
      endfunction
    endclass

    module top;
      sync_void_vif_if u_if();
      virtual sync_void_vif_if vif;
      int a0[4];
      int m_nz[1:2][3:1];

      function int run_sync_calls(SyncVoidWorker w, int dyn);
        int q_src[$];
        int da_src[];
        int r1;
        int r2;
        int r3;
        q_src = '{10, 20, 30};
        da_src = '{5, 15};

        w.process_all(a0, m_nz[dyn], m_nz[1]);
        r1 = w.acc;
        w.sum_cross(q_src, da_src);
        r2 = w.acc;
        vif.record_and_bump_da(a0, m_nz[dyn], m_nz[1]);
        r3 = vif.last_sum;
        $display("sync=%0d,%0d,%0d", r1, r2, r3);
        return r1 + r2 + r3;
      endfunction

      initial begin
        automatic SyncVoidWorker w = new();
        automatic int total = 0;
        vif = u_if;
        a0[0] = 1; a0[1] = 2; a0[2] = 3; a0[3] = 4;
        m_nz[1][3] = 1; m_nz[1][2] = 2; m_nz[1][1] = 3;
        m_nz[2][3] = 4; m_nz[2][2] = 5; m_nz[2][1] = 6;

        total = run_sync_calls(w, 2);
        $display("tot=%0d m1=%0d,%0d m2=%0d,%0d",
                 total, m_nz[1][3], m_nz[1][1], m_nz[2][3], m_nz[2][1]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "sync=485,400,470\n"
            "tot=1355 m1=61,63 m2=19,21\n");
}

TEST(SvppHvlTest, PositionalCtorNestedCollectionLiteralsDirectCall) {
  constexpr const char* kSrc = R"sv(
    typedef struct packed {
      logic [7:0] hi;
      logic [7:0] lo;
    } ctor_pair_t;

    class NestedLitCtor;
      int sum_da;
      int sum_q;
      int sum_pairs;

      function new(int m_da[][], int m_q[$][$], ctor_pair_t m_p[][]);
        int s1;
        int s2;
        int s3;
        s1 = m_da.size() * 1000;
        for (int r = 0; r < m_da.size(); r++) begin
          s1 = s1 + m_da[r].size() * 100;
          for (int c = 0; c < m_da[r].size(); c++) begin
            s1 = s1 + m_da[r][c];
          end
        end
        s2 = m_q.size() * 1000;
        for (int r = 0; r < m_q.size(); r++) begin
          s2 = s2 + m_q[r].size() * 100;
          for (int c = 0; c < m_q[r].size(); c++) begin
            s2 = s2 + m_q[r][c];
          end
        end
        s3 = m_p.size() * 1000;
        for (int r = 0; r < m_p.size(); r++) begin
          for (int c = 0; c < m_p[r].size(); c++) begin
            s3 = s3 + int'(m_p[r][c].hi) * 10 + int'(m_p[r][c].lo);
          end
        end
        sum_da = s1;
        sum_q = s2;
        sum_pairs = s3;
      endfunction
    endclass

    module top;
      initial begin
        automatic NestedLitCtor obj = new(
            '{ '{1, 2, 3}, '{4, 5, 6} },
            '{ '{10, 20}, '{30, 40, 50} },
            '{ '{ '{8'd1, 8'd2}, '{8'd3, 8'd4} }, '{ '{8'd5, 8'd6} } });
        $display("ctor=%0d,%0d,%0d", obj.sum_da, obj.sum_q, obj.sum_pairs);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "ctor=2621,2650,2102\n");
}

TEST(SvppHvlTest, ParamClassScopedTypedefAndBareDefaultGrowth) {
  constexpr const char* kSrc = R"sv(
    class C #(int W = 4);
      typedef logic [W-1:0] vec_t;
    endclass

    class Bd1 #(int V = 1);
      localparam int VAL = V;
    endclass
    class Bd2 #(int V = 2);
      localparam int VAL = V;
    endclass
    class Bd3 #(int V = 3);
      localparam int VAL = V;
    endclass
    class Bd4 #(int V = 4);
      localparam int VAL = V;
    endclass

    class Outer #(int M = 8);
      typedef C#(M)::vec_t my_t;
      localparam type T = C#(M)::vec_t;
      Bd1 b1;
      Bd2 b2;
      Bd3 b3;
      Bd4 b4;
      C#(M)::vec_t data;
      my_t mdata;
      T tdata;

      function int widths();
        return $bits(data) * 10000 + $bits(mdata) * 100 + $bits(tdata);
      endfunction
    endclass

    module top;
      initial begin
        automatic Outer#(16) o16 = new();
        automatic Outer o8 = new();
        o16.data = 16'ha55a;
        o16.mdata = 16'h1234;
        o16.tdata = 16'h00ff;
        o8.data = 8'h5a;
        $display("w16=%0d w8=%0d v=%0h,%0h,%0h,%0h bd=%0d",
                 o16.widths(), o8.widths(), o16.data, o16.mdata, o16.tdata, o8.data,
                 Bd1::VAL + Bd2::VAL + Bd3::VAL + Bd4::VAL);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "w16=161616 w8=80808 v=a55a,1234,ff,5a bd=10\n");
}

TEST(SvppHvlTest, ClassExtendsParameterizedScopedTypedefAlias) {
  constexpr const char* kSrc = R"sv(
    class RealBase #(int W = 4);
      int w;
      function new();
        w = W;
      endfunction
    endclass

    class C #(int W = 4);
      typedef RealBase#(W) Base;
    endclass

    typedef C#(8)::Base alias_t;

    class D extends alias_t;
      function int get();
        return w;
      endfunction
    endclass

    class Holder #(int W = 4);
      class Base;
        int v = 42;
      endclass
    endclass

    typedef Holder#(8)::Base nested_alias_t;

    class D2 extends nested_alias_t;
      function int get();
        return v + 1;
      endfunction
    endclass

    module top;
      initial begin
        automatic D d = new();
        automatic D2 d2 = new();
        $display("ext=%0d,%0d", d.get(), d2.get());
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "ext=8,43\n");
}

TEST(SvppHvlTest, TwoDimQueueMailboxLiteralSurvivesGc) {
  constexpr const char* kSrc = R"sv(
    class Junk;
      int x;
      function new(int v);
        x = v;
      endfunction
    endclass

    module top;
      mailbox q[$][$];

      initial begin
        automatic mailbox lq[$][$];
        automatic mailbox mb1 = new();
        automatic mailbox mb2 = new();
        automatic mailbox lmb1 = new();
        automatic mailbox lmb2 = new();
        automatic mailbox tm1, tm2;
        automatic int v1, v2, lv1, lv2;

        mb1.put(11);
        mb2.put(22);
        lmb1.put(33);
        lmb2.put(44);

        q.push_back('{});
        q[0] = '{mb1, mb2};
        lq.push_back('{});
        lq[0] = '{lmb1, lmb2};

        mb1 = null;
        mb2 = null;
        lmb1 = null;
        lmb2 = null;

        // Churn unreachable objects & mailboxes to trigger multiple mid-sim GC cycles.
        for (int i = 0; i < 32; i++) begin
          automatic Junk j = new(i);
          automatic mailbox dead_mb = new();
          dead_mb.put(i);
          if (j.x < 0) $display("UNREACHABLE");
        end

        q[0][0].get(v1);
        q[0][1].get(v2);
        tm1 = lq[0][0];
        tm2 = lq[0][1];
        tm1.get(lv1);
        tm2.get(lv2);
        $display("mb=%0d,%0d,%0d,%0d", v1, v2, lv1, lv2);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("two_dim_q_mb_gc.sv", std::string(kSrc));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::RunOptions opts;
  opts.max_time = 200;
  opts.hvl_gc_threshold = 2u;
  svpp::sim::Kernel kernel(*design, opts);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "mb=11,22,33,44\n");
}

TEST(SvppHvlTest, PackageMultiDimFixedArrayInitializer) {
  constexpr const char* kSrc = R"sv(
    package p;
      int mat[2][2] = '{'{1, 2}, '{3, 4}};
    endpackage

    module top;
      initial begin
        $display("mat=%0d,%0d,%0d,%0d",
                 p::mat[0][0], p::mat[0][1], p::mat[1][0], p::mat[1][1]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "mat=1,2,3,4\n");
}

}  // namespace
