// =============================================================================
// svpp_uvm_verif_lowering_test.cpp — End-to-End UVM Verification Lowering Tests
// Covers function/block `import pkg::*`, `const ref` forwarding, function-local
// `localparam`s, `localparam real` & class const arrays, queue-of-structs
// assignment patterns, `$size(vif.sig)`, bare §13.5.5 method calls, and inline
// `randomize() with { ... }` (`$bits`, pure helpers, concat, inherited/non-rand
// target fields).
// =============================================================================

#include <gtest/gtest.h>

#include <cmath>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

namespace {

using namespace svpp;

std::string RunVerifSv(std::string_view sv, const char* filename, bool attach_crave = false) {
  frontend::CompileOptions copts;
  copts.features.enable_crv = attach_crave;
  auto compiled = frontend::CompileStringWithDiagnostics(filename, std::string(sv), copts);
  EXPECT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  if (!compiled.design.has_value()) {
    return "";
  }
  sim::Kernel kernel(*compiled.design);
#ifdef SVPP_HAS_CRAVE
  std::unique_ptr<sim::ConstraintSolver> solver;
  if (attach_crave) {
    solver = crave_adapter::CreateCraveSolver();
    kernel.SetConstraintSolver(solver.get());
  }
#else
  (void)attach_crave;
#endif
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().message);
  return res.has_value() ? res->stdout_text : "";
}

TEST(UvmVerifLoweringTest, FunctionAndBlockBodyImportExposesParamsTypesAndFunctions) {
  constexpr std::string_view kSv = R"(
package const_scale_pkg;
  localparam int SCALE_LOG2 = 3;
  typedef logic [7:0] byte_u_t;
  typedef enum int { MODE_A = 10, MODE_B = 20 } mode_e;
  function automatic int add_scale(input int x);
    return x + (1 << SCALE_LOG2);
  endfunction
endpackage

package blk_only_pkg;
  localparam int BLK_BIAS = 5;
endpackage

package stim_helper_pkg;
  class stim_util;
    static function int compute_shifted(input int v);
      import const_scale_pkg::*;
      byte_u_t masked;
      int res;
      masked = byte_u_t'(v);
      res = add_scale(int'(masked) << SCALE_LOG2) + int'(MODE_B);
      begin
        import blk_only_pkg::*;
        res += BLK_BIAS;
      end
      return res;
    endfunction
  endclass
endpackage

module top;
  import stim_helper_pkg::*;
  initial begin
    $display("V=%0d", stim_util::compute_shifted(4));
  end
endmodule
)";
  // (4 << 3) = 32, add_scale(32) = 32 + 8 = 40, + 20 = 60, + 5 = 65.
  EXPECT_EQ(RunVerifSv(kSv, "fn_blk_import.sv"), "V=65\n");

  // Verify block-scoped import does NOT leak after `end`.
  constexpr std::string_view kLeakSv = R"(
package leak_p;
  localparam int SECRET = 99;
endpackage
module top;
  function automatic int bad();
    int r = 0;
    begin
      import leak_p::*;
      r = SECRET;
    end
    r += SECRET;
    return r;
  endfunction
  initial $display("%0d", bad());
endmodule
)";
  auto bad = frontend::CompileStringWithDiagnostics("blk_import_leak.sv", std::string(kLeakSv));
  EXPECT_TRUE(bad.diagnostics.HasErrors());
}

TEST(UvmVerifLoweringTest, ConstRefForwardedToConstRefCalleeAllowedAndMutableRejected) {
  constexpr std::string_view kSv = R"(
package adapter_pkg;
  typedef struct packed {
    logic [15:0] addr;
    logic [31:0] data;
  } bus_op_t;

  class base_adapter;
    virtual function int reg2bus(const ref bus_op_t rw);
      return int'(rw.addr) + int'(rw.data);
    endfunction
  endclass

  class tag_adapter extends base_adapter;
    static function int read_pair(const ref bus_op_t op);
      return int'(op.addr) * 2 + int'(op.data);
    endfunction

    static function int forward_static(const ref bus_op_t op);
      return read_pair(op);
    endfunction

    virtual function int reg2bus(const ref bus_op_t rw);
      return super.reg2bus(rw) + forward_static(rw);
    endfunction
  endclass
endpackage

module top;
  import adapter_pkg::*;
  initial begin
    automatic tag_adapter adp = new();
    automatic bus_op_t rw = '{addr: 16'd10, data: 32'd5};
    // super.reg2bus = 15; forward_static = 25 -> total = 40
    $display("R=%0d", adp.reg2bus(rw));
  end
endmodule
)";
  EXPECT_EQ(RunVerifSv(kSv, "const_ref_forward.sv"), "R=40\n");

  // Forwarding `const ref` into a mutable `ref` callee must still be rejected.
  constexpr std::string_view kBadSv = R"(
package bad_ref_pkg;
  class helper;
    static function void mutate(ref int x);
      x = 42;
    endfunction
    static function void bad_fwd(const ref int y);
      mutate(y);
    endfunction
  endclass
endpackage
module top;
  import bad_ref_pkg::*;
  initial begin
    automatic int v = 1;
    helper::bad_fwd(v);
  end
endmodule
)";
  auto bad = frontend::CompileStringWithDiagnostics("const_ref_mut_reject.sv", std::string(kBadSv));
  EXPECT_TRUE(bad.diagnostics.HasErrors());
}

TEST(UvmVerifLoweringTest, FunctionAndBlockLocalLocalparamsInPartSelectsAndArrays) {
  constexpr std::string_view kSv = R"(
package sb_lp_pkg;
  class mem_sb;
    function int extract_half(input logic [31:0] line, input int k);
      localparam int HALF_W = 4;
      localparam int BANK_W = HALF_W * 2;
      localparam int LUT [4] = '{3, 1, 4, 2};
      logic [BANK_W/2-1:0] nib;
      int acc = 0;
      nib = line[k * BANK_W +: BANK_W / 2];
      foreach (LUT[i]) begin
        acc += LUT[i];
      end
      begin
        localparam int SHIFT = 2;
        acc += int'(nib) << SHIFT;
      end
      return acc;
    endfunction
  endclass
endpackage

module top;
  import sb_lp_pkg::*;
  initial begin
    automatic mem_sb sb = new();
    // line = 32'h1234_5678, k = 1 -> bits [11:8] = 4'h6; LUT sum = 10; 6 << 2 = 24 -> 34
    $display("OUT=%0d", sb.extract_half(32'h1234_5678, 1));
  end
endmodule
)";
  EXPECT_EQ(RunVerifSv(kSv, "fn_localparam_partsel.sv"), "OUT=34\n");
}

TEST(UvmVerifLoweringTest, LocalparamRealClassConstArraysAndBareZeroArgMethod) {
  constexpr std::string_view kSv = R"(
package real_arr_pkg;
  class timing_cfg;
    localparam real CLK_REF_PERIOD_NS = 1000.0 / 25.0;
    localparam real RATE_TOL = 0.25;
    localparam real THRESH_NS = CLK_REF_PERIOD_NS * RATE_TOL;
  endclass

  class req_item;
    localparam int REQ_OPCS [3] = '{8'h11, 8'h22, 8'h33};
    function string get_full_name();
      return "top.req0";
    endfunction
    function string report_id();
      // IEEE 1800-2023 §13.5.5 zero-argument method call without parentheses.
      return get_full_name;
    endfunction
  endclass

  class drv_cls;
    localparam int ALL_OPCS [4] = '{8'h11, 8'h22, 8'h33, 8'h44};
    localparam real LOCAL_LIM = timing_cfg::THRESH_NS + 2.5;
    function void check();
      int sum_req = 0;
      int hit_in = 0;
      foreach (req_item::REQ_OPCS[i]) begin
        sum_req += req_item::REQ_OPCS[i];
      end
      if (8'h22 inside {req_item::REQ_OPCS} && !(8'h99 inside {ALL_OPCS})) begin
        hit_in = 1;
      end
      $display("LIM=%0d SUM=%0h HIT=%0d SZ=%0d", int'(LOCAL_LIM * 10.0), sum_req, hit_in,
               $size(ALL_OPCS));
    endfunction
  endclass
endpackage

module top;
  import real_arr_pkg::*;
  initial begin
    automatic drv_cls d = new();
    automatic req_item it = new();
    d.check();
    $display("NAME=%s", it.report_id());
  end
endmodule
)";
  // CLK_REF_PERIOD_NS = 40.0, THRESH_NS = 10.0, LOCAL_LIM = 12.5 -> *10 = 125
  // REQ_OPCS sum = 0x11 + 0x22 + 0x33 = 0x66
  EXPECT_EQ(RunVerifSv(kSv, "real_const_arr_bare_method.sv"),
            "LIM=125 SUM=66 HIT=1 SZ=4\nNAME=top.req0\n");
}

TEST(UvmVerifLoweringTest, QueueOfStructsAssignmentPatternsAndPushBack) {
  constexpr std::string_view kSv = R"(
package perf_probe_pkg;
  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
    logic [7:0] c;
  } perf_ctr_t;
  typedef perf_ctr_t perf_ctr_q_t[$];

  class perf_probe;
    perf_ctr_t m_ctr[2];
    perf_ctr_t runs[$][$];

    static function int sum_q(input perf_ctr_t q[$]);
      int s = 0;
      foreach (q[i]) begin
        s += int'(q[i].a) + int'(q[i].b) + int'(q[i].c);
      end
      return s;
    endfunction

    function void run_test();
      perf_ctr_q_t q1;
      perf_ctr_t q2[$];
      m_ctr[0] = '{8'd1, 8'd2, 8'd3};
      m_ctr[1] = '{8'd4, 8'd5, 8'd6};
      runs.push_back('{});
      runs[0].push_back('{8'd10, 8'd20, 8'd30});
      q1 = '{m_ctr[0]};
      q2 = '{m_ctr[0], m_ctr[1]};
      $display("R0=%0d Q1=%0d Q2=%0d ARG=%0d",
               int'(runs[0][0].a + runs[0][0].b + runs[0][0].c),
               sum_q(q1), sum_q(q2), sum_q('{m_ctr[1]}));
    endfunction
  endclass
endpackage

module top;
  import perf_probe_pkg::*;
  initial begin
    automatic perf_probe p = new();
    p.run_test();
  end
endmodule
)";
  EXPECT_EQ(RunVerifSv(kSv, "queue_of_structs_pat.sv"), "R0=60 Q1=6 Q2=21 ARG=15\n");
}

TEST(UvmVerifLoweringTest, ArrayQueriesOnVirtualInterfaceMembers) {
  constexpr std::string_view kSv = R"(
interface pmon_if;
  logic [15:4] win_ext_full;
  logic [7:0]  mat [0:3];
endinterface

interface uninst_if;
  logic [31:0] bus_data;
endinterface

package scb_vif_pkg;
  class scb_cls;
    virtual pmon_if pmon_vif;
    virtual uninst_if un_vif;
    function void report();
      $display("SZ=%0d HI=%0d LO=%0d MSZ=%0d MD=%0d USZ=%0d",
               $size(pmon_vif.win_ext_full),
               $high(pmon_vif.win_ext_full),
               $low(pmon_vif.win_ext_full),
               $size(pmon_vif.mat, 1),
               $dimensions(pmon_vif.mat),
               $size(un_vif.bus_data));
    endfunction
  endclass
endpackage

module top;
  import scb_vif_pkg::*;
  pmon_if u_pmon();
  initial begin
    automatic scb_cls scb = new();
    scb.pmon_vif = u_pmon;
    scb.report();
  end
endmodule
)";
  EXPECT_EQ(RunVerifSv(kSv, "vif_array_queries.sv"), "SZ=12 HI=15 LO=4 MSZ=4 MD=2 USZ=32\n");
}

#ifdef SVPP_HAS_CRAVE
TEST(UvmVerifLoweringTest, InlineRandomizeWithBitsHelpersConcatAndInheritedNonRandFields) {
  constexpr std::string_view kSvDet = R"(
package crv_ext_pkg;
  function automatic int calc_offset(input int base_v);
    return base_v + 4;
  endfunction

  class base_tx;
    rand logic [7:0] addr;
    logic [3:0] dest;  // inherited non-rand field
    localparam int REQ_OPCS [3] = '{8'h10, 8'h20, 8'h30};
  endclass

  class child_tx extends base_tx;
    rand logic [3:0] row;
    rand logic [3:0] col;
    rand logic [7:0] opc;
  endclass

  class plain_state_tx;
    logic [7:0] addr;
    logic [3:0] dest;
  endclass

  class seq_runner;
    int col_ids[$];
    int step_lut[2];

    function int get_base();
      return 12;
    endfunction

    function void run_all();
      child_tx tx = new();
      plain_state_tx ptx = new();
      int ok1 = 0, ok2 = 0, ok3 = 0;
      int a1 = 0, rc1_ok = 0, opc1_ok = 0;
      col_ids = '{8'h23, 8'h45};
      step_lut[0] = 8'h20;
      step_lut[1] = 8'h30;
      tx.dest = 4'h7;

      ok1 = tx.randomize() with {
        addr == $bits(addr) + calc_offset(local::get_base());
        {row, col} inside {local::col_ids};
        opc inside {base_tx::REQ_OPCS};
        dest == 4'h7;
      };
      a1 = int'(tx.addr);
      rc1_ok = ({tx.row, tx.col} == 8'h23 || {tx.row, tx.col} == 8'h45) ? 1 : 0;
      opc1_ok = (tx.opc == 8'h10 || tx.opc == 8'h20 || tx.opc == 8'h30) ? 1 : 0;

      for (int j = 0; j < 2; j++) begin
        ok2 = tx.randomize() with {
          opc == local::step_lut[j];
          {row, col} == 8'h45;
        };
      end

      ok3 = ptx.randomize(dest, addr) with {
        dest == 4'h9;
        addr == 8'h2A;
      };

      $display("OK=%0d,%0d,%0d A1=%0d RC1=%0d OPC1=%0d RC2=%02h OPC2=%02h P=%0h:%02h",
               ok1, ok2, ok3, a1, rc1_ok, opc1_ok, {tx.row, tx.col}, tx.opc, ptx.dest, ptx.addr);
    endfunction
  endclass
endpackage

module top;
  import crv_ext_pkg::*;
  initial begin
    automatic seq_runner sr = new();
    sr.run_all();
  end
endmodule
)";
  EXPECT_EQ(RunVerifSv(kSvDet, "crv_inline_with_ext.sv", /*attach_crave=*/true),
            "OK=1,1,1 A1=24 RC1=1 OPC1=1 RC2=45 OPC2=30 P=9:2a\n");
}
#endif

TEST(UvmVerifLoweringTest, LocalBlockVarForLoopAndStaticShadowOuterLocalparam) {
  constexpr std::string_view kSv = R"(
module top;
  function automatic void probe(output int blk_v, output int sum_v, output int st_v,
                                output int out_v);
    localparam int N = 4;
    int acc = 0;
    begin
      int N = 10;
      blk_v = N;
    end
    for (int N = 0; N < 5; N++) begin
      acc += N;
    end
    sum_v = acc;
    begin
      static int N = 7;
      N = N + 1;
      st_v = N;
    end
    out_v = N;
  endfunction
  initial begin
    automatic int a, b, c, d, a2, b2, c2, d2;
    probe(a, b, c, d);
    probe(a2, b2, c2, d2);
    $display("%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d", a, b, c, d, a2, b2, c2, d2);
  end
endmodule
)";
  EXPECT_EQ(RunVerifSv(kSv, "localparam_shadow_block_for_static.sv"), "10,10,8,4|10,10,9,4\n");
}

TEST(UvmVerifLoweringTest, ConstRefForwardedToNonStaticMethodMutableRejected) {
  constexpr std::string_view kOkSv = R"(
package cr_ok_pkg;
  class box;
    function int read_cr(const ref int x); return x + 10; endfunction
    function int read_in(input int x); return x * 2; endfunction
    function int fwd(const ref int y); return read_cr(y) + read_in(y); endfunction
  endclass
endpackage
module top;
  import cr_ok_pkg::*;
  initial begin
    automatic box b = new();
    automatic int v = 5;
    $display("S=%0d", b.fwd(v));
  end
endmodule
)";
  EXPECT_EQ(RunVerifSv(kOkSv, "const_ref_nonstatic_ok.sv"), "S=25\n");

  constexpr std::string_view kBadRefSv = R"(
package cr_bad_ref_pkg;
  class box;
    function void mut_ref(ref int x); x = 9; endfunction
    function void bad_fwd(const ref int y); mut_ref(y); endfunction
  endclass
endpackage
module top;
  import cr_bad_ref_pkg::*;
  initial begin
    automatic box b = new();
    automatic int v = 1;
    b.bad_fwd(v);
  end
endmodule
)";
  EXPECT_TRUE(
      frontend::CompileStringWithDiagnostics("const_ref_nonstatic_ref.sv", std::string(kBadRefSv))
          .diagnostics.HasErrors());

  constexpr std::string_view kBadOutSv = R"(
package cr_bad_out_pkg;
  class box;
    function void mut_out(output int x); x = 9; endfunction
    function void bad_fwd(const ref int y); mut_out(y); endfunction
  endclass
endpackage
module top;
  import cr_bad_out_pkg::*;
  initial begin
    automatic box b = new();
    automatic int v = 1;
    b.bad_fwd(v);
  end
endmodule
)";
  EXPECT_TRUE(
      frontend::CompileStringWithDiagnostics("const_ref_nonstatic_out.sv", std::string(kBadOutSv))
          .diagnostics.HasErrors());
}

TEST(UvmVerifLoweringTest, LocalImportPrecedenceNestedShadowAndExplicitBeatsWildcard) {
  constexpr std::string_view kSv = R"(
package p1;
  localparam int K = 11;
  localparam real GAIN = 1.5;
  typedef logic [7:0] w_t;
  function automatic int get_v(); return 101; endfunction
endpackage

package p2;
  localparam int K = 22;
  localparam real GAIN = 2.5;
  typedef logic [15:0] w_t;
  function automatic int get_v(); return 202; endfunction
endpackage

module top;
  function automatic void check();
    int k_in = 0, f_in = 0, b_in = 0, s_in = 0, r_in = 0;
    int k_ex = 0, b_ex = 0, r_ex = 0;
    begin
      import p1::*;
      begin
        import p2::*;
        localparam real R_IN = GAIN * 10.0;
        w_t v;
        k_in = K;
        f_in = get_v();
        b_in = $bits(v);
        s_in = $size(w_t);
        r_in = int'(R_IN);
      end
    end
    begin
      import p1::K;
      import p1::w_t;
      import p1::GAIN;
      import p2::*;
      localparam real R_EX = GAIN * 10.0;
      w_t v;
      k_ex = K;
      b_ex = $bits(v);
      r_ex = int'(R_EX);
    end
    $display("IN=%0d,%0d,%0d,%0d,%0d EX=%0d,%0d,%0d",
             k_in, f_in, b_in, s_in, r_in, k_ex, b_ex, r_ex);
  endfunction
  initial check();
endmodule
)";
  EXPECT_EQ(RunVerifSv(kSv, "local_import_precedence.sv"), "IN=22,202,16,16,25 EX=11,8,15\n");
}

TEST(UvmVerifLoweringTest, EvalStaticRealCastDivisionPreservesFraction) {
  constexpr std::string_view kSv = R"(
package real_div_pkg;
  class ratio_cfg;
    localparam real R_CLS = real'(3) / 2;
    localparam real R_SR = shortreal'(3) / 2;
    static function void report();
      localparam real R_FN = real'(3) / 2;
      localparam real R_RT = realtime'(5) / 2;
      $display("C=%0d S=%0d F=%0d T=%0d",
               int'(R_CLS * 10.0), int'(R_SR * 10.0), int'(R_FN * 10.0), int'(R_RT * 10.0));
    endfunction
  endclass
endpackage
module top;
  import real_div_pkg::*;
  initial ratio_cfg::report();
endmodule
)";
  EXPECT_EQ(RunVerifSv(kSv, "real_cast_div.sv"), "C=15 S=15 F=15 T=25\n");
}

TEST(UvmVerifLoweringTest, BareClassMethodStaticAllowedAndVoidOrRequiredArgRejected) {
  constexpr std::string_view kOkSv = R"(
package bare_ok_pkg;
  class util_c;
    static function int base_id(); return 42; endfunction
    static function int def_id(input int v = 7); return v; endfunction
    static function int run_static(); return base_id + def_id; endfunction
  endclass
endpackage
module top;
  import bare_ok_pkg::*;
  initial $display("S=%0d", util_c::run_static());
endmodule
)";
  EXPECT_EQ(RunVerifSv(kOkSv, "bare_static_method_ok.sv"), "S=49\n");

  constexpr std::string_view kVoidBadSv = R"(
package bare_void_pkg;
  class util_c;
    function void noop(); endfunction
    function int bad(); return noop; endfunction
  endclass
endpackage
module top;
  import bare_void_pkg::*;
  initial begin
    automatic util_c u = new();
    $display("%0d", u.bad());
  end
endmodule
)";
  EXPECT_TRUE(frontend::CompileStringWithDiagnostics("bare_void_reject.sv", std::string(kVoidBadSv))
                  .diagnostics.HasErrors());

  constexpr std::string_view kReqArgBadSv = R"(
package bare_req_pkg;
  class util_c;
    function int need_x(input int x); return x; endfunction
    function int bad(); return need_x; endfunction
  endclass
endpackage
module top;
  import bare_req_pkg::*;
  initial begin
    automatic util_c u = new();
    $display("%0d", u.bad());
  end
endmodule
)";
  EXPECT_TRUE(
      frontend::CompileStringWithDiagnostics("bare_req_arg_reject.sv", std::string(kReqArgBadSv))
          .diagnostics.HasErrors());

  constexpr std::string_view kNonStaticFromStaticBadSv = R"(
package bare_inst_in_static_pkg;
  class util_c;
    function int inst_v(); return 3; endfunction
    static function int bad(); return inst_v; endfunction
  endclass
endpackage
module top;
  import bare_inst_in_static_pkg::*;
  initial $display("%0d", util_c::bad());
endmodule
)";
  EXPECT_TRUE(frontend::CompileStringWithDiagnostics("bare_nonstatic_in_static_reject.sv",
                                                     std::string(kNonStaticFromStaticBadSv))
                  .diagnostics.HasErrors());
}

TEST(UvmVerifLoweringTest, LocalMultiDimQueuesOfStructsPushBack) {
  constexpr std::string_view kSv = R"(
module top;
  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
    logic [7:0] c;
  } my_s;
  typedef my_s my_q_t[$];
  initial begin
    automatic my_s runs[$][$];
    automatic my_s q3[$][$][$];
    automatic my_q_t tq;
    automatic my_q_t tq2[$];
    runs.push_back('{});
    runs[0].push_back('{8'd10, 8'd20, 8'd30});
    q3.push_back('{});
    q3[0].push_back('{});
    q3[0][0].push_back('{8'd1, 8'd2, 8'd3});
    tq.push_back('{8'd7, 8'd8, 8'd9});
    tq2.push_back('{});
    tq2[0].push_back('{8'd4, 8'd5, 8'd6});
    $display("Q2=%0d,%0d,%0d Q3=%0d,%0d,%0d TQ=%0d,%0d,%0d TQ2=%0d,%0d,%0d",
             runs[0][0].a, runs[0][0].b, runs[0][0].c,
             q3[0][0][0].a, q3[0][0][0].b, q3[0][0][0].c,
             tq[0].a, tq[0].b, tq[0].c, tq2[0][0].a, tq2[0][0].b, tq2[0][0].c);
  end
endmodule
)";
  EXPECT_EQ(RunVerifSv(kSv, "local_2d_3d_struct_queues.sv"),
            "Q2=10,20,30 Q3=1,2,3 TQ=7,8,9 TQ2=4,5,6\n");
}

#ifdef SVPP_HAS_CRAVE
TEST(UvmVerifLoweringTest, InlineRandomizeNestedLocalPrefixInArrayIndexCapture) {
  constexpr std::string_view kSv = R"(
package crv_local_idx_pkg;
  class pkt_tx;
    rand logic [7:0] opc;
    rand int j;
  endclass
  class seq_drv;
    int step_lut[3];
    function void run_seq();
      pkt_tx tx = new();
      int ok = 1;
      int got[3];
      step_lut[0] = 8'h11;
      step_lut[1] = 8'h22;
      step_lut[2] = 8'h33;
      for (int j = 0; j < 3; j++) begin
        ok &= tx.randomize() with {
          j == 0;
          opc == step_lut[local::j];
        };
        got[j] = int'(tx.opc);
      end
      $display("OK=%0d G=%02h,%02h,%02h", ok, got[0], got[1], got[2]);
    endfunction
  endclass
endpackage
module top;
  import crv_local_idx_pkg::*;
  initial begin
    automatic seq_drv d = new();
    d.run_seq();
  end
endmodule
)";
  EXPECT_EQ(RunVerifSv(kSv, "crv_nested_local_idx.sv", /*attach_crave=*/true), "OK=1 G=11,22,33\n");
}
#endif

TEST(UvmVerifLoweringTest, RealParamShadowingAndLocalImportShadowsEnclosingScope) {
  constexpr std::string_view kSv = R"(
package shadow_imp_pkg;
  localparam int X = 100;
  localparam real RX = 3.0;
  localparam int K = 11;
  localparam int ARR[3] = '{1, 2, 3};
  int g_cnt = 0;
  int q[$] = '{11, 22};
  function automatic int helper(); return 11; endfunction
  function automatic void bump(); g_cnt = g_cnt + 11; endfunction
endpackage
module top;
  import shadow_imp_pkg::X;
  localparam int RX = 100;
  localparam int K = 99;
  class base_c; localparam int CX = 100; endclass
  class sub_c extends base_c;
    localparam real CX = 3.0;
    localparam real CY = CX / 2;
    localparam int ARR[5] = '{10, 20, 30, 40, 50};
    int g_cnt = 999;
    static int q[$] = '{99, 88};
    static function int helper(); return 99; endfunction
    static function void bump(); endfunction
    function void check();
      import shadow_imp_pkg::*;
      localparam real X = 3.0, Y = X / 2, RY = RX / 2;
      localparam int M = K;
      int r = K, sum = 0;
      foreach (ARR[i]) sum = sum + ARR[i];
      bump();
      g_cnt = g_cnt + 1;
      q[0] = 77;
      $display("Y=%0d CY=%0d RY=%0d M=%0d R=%0d H=%0d SZ=%0d A0=%0d S=%0d G=%0d Q=%0d,%0d",
               int'(Y * 10.0), int'(CY * 10.0), int'(RY * 10.0), M, r, helper(), $size(ARR),
               ARR[0], sum, shadow_imp_pkg::g_cnt, q[0], shadow_imp_pkg::q[0]);
    endfunction
  endclass
  initial begin automatic sub_c s = new(); s.check(); end
endmodule
)";
  EXPECT_EQ(RunVerifSv(kSv, "real_shadow_and_local_imp_prec.sv"),
            "Y=15 CY=15 RY=15 M=11 R=11 H=11 SZ=3 A0=1 S=6 G=12 Q=77,77\n");
}

}  // namespace
