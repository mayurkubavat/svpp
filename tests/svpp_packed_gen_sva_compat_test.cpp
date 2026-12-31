/**
 * @file svpp_packed_gen_sva_compat_test.cpp
 * @brief Regression suite covering generate-prefixed type lookup, IEEE 1800-2023 §7.4.1 signed
 *        typedef packed-array element semantics, SVA action-block `%m`/`%t` hierarchy scope
 *        binding, and `$psprintf` runtime/compile-time/elaboration-time formatting.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

namespace {

using namespace svpp;

std::string RunAndCaptureStdout(std::string_view sv_source, sim::RunOptions opts = {},
                                bool enable_crv = false) {
  frontend::CompileOptions copts;
  copts.features.enable_crv = enable_crv;
  auto compiled = frontend::CompileStringWithDiagnostics("packed_gen_sva_compat.sv",
                                                         std::string(sv_source), copts);
  EXPECT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  if (compiled.diagnostics.HasErrors() || !compiled.design.has_value()) {
    return {};
  }
  sim::Kernel kernel(*compiled.design, opts);
#ifdef SVPP_HAS_CRAVE
  std::unique_ptr<sim::ConstraintSolver> solver;
  if (enable_crv) {
    solver = crave_adapter::CreateCraveSolver();
    kernel.SetConstraintSolver(solver.get());
  }
#endif
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().message);
  return res.has_value() ? res->stdout_text : std::string{};
}

// =============================================================================
// 1. Generate-prefixed signal_types / array_elem_types lookup
// =============================================================================

TEST(GeneratePrefixedTypeLookupTest, NestedGenerateStructPatternsAndFieldWrites) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  typedef struct packed {
    logic [7:0] tag;
    logic [15:0] payload;
  } pkt_t;

  genvar g;
  generate
    for (g = 0; g < 2; g++) begin : gen_lane
      if (1) begin : gen_inner
        pkt_t p;
        pkt_t tbl [0:1];
        pkt_t q [$];
        initial begin
          p = '{tag: 8'(8'h10 + g), payload: 16'(16'h1000 + g)};
          p.tag = p.tag + 8'h01;
          tbl[0] = '{tag: 8'(8'h20 + g), payload: 16'(16'h2000 + g)};
          tbl[1] = '{tag: 8'(8'h30 + g), payload: 16'(16'h3000 + g)};
          tbl[1].payload = 16'(16'h4000 + g);
          q.push_back('{tag: 8'(8'h50 + g), payload: 16'(16'h5000 + g)});
          #1;
          $display("L%0d: p=%02h_%04h t0=%02h_%04h t1=%02h_%04h q=%02h_%04h",
                   g, p.tag, p.payload, tbl[0].tag, tbl[0].payload,
                   tbl[1].tag, tbl[1].payload, q[0].tag, q[0].payload);
        end
      end
    end
  endgenerate
endmodule
)");
  EXPECT_NE(out.find("L0: p=11_1000 t0=20_2000 t1=30_4000 q=50_5000"), std::string::npos) << out;
  EXPECT_NE(out.find("L1: p=12_1001 t0=21_2001 t1=31_4001 q=51_5001"), std::string::npos) << out;
}

TEST(GeneratePrefixedTypeLookupTest, TypenamePercentPAndCrossScopeNonAliasing) {
  const std::string out = RunAndCaptureStdout(R"(
module leaf;
  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } leaf_s_t;
  leaf_s_t s;
  initial begin
    s = '{hi: 4'hA, lo: 4'h5};
  end
endmodule

module top;
  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
  } parent_s_t;

  // Outer module signal shadowed by generate-local queue with a different element type.
  logic [3:0] q [$];

  generate
    if (1) begin : gen_wrap
      parent_s_t s;
      parent_s_t arr [0:1];
      parent_s_t q [$];
      leaf u_leaf();
      initial begin
        s = '{a: 8'd12, b: 8'd34};
        arr[0] = '{a: 8'd1, b: 8'd2};
        arr[1] = '{a: 8'd3, b: 8'd4};
        q.push_back('{a: 8'd7, b: 8'd9});
        #1;
        $display("TY=%s", $typename(s));
        $display("P_ARR=%p", arr);
        $display("Q0=%0d_%0d", q[0].a, q[0].b);
        $display("CHILD=%0h_%0h", u_leaf.s.hi, u_leaf.s.lo);
      end
    end
  endgenerate
endmodule
)");
  EXPECT_NE(out.find("TY=struct packed"), std::string::npos) << out;
  EXPECT_NE(out.find("P_ARR='{'{a:1, b:2}, '{a:3, b:4}}"), std::string::npos) << out;
  EXPECT_NE(out.find("Q0=7_9"), std::string::npos) << out;
  EXPECT_NE(out.find("CHILD=a_5"), std::string::npos) << out;
}

TEST(GeneratePrefixedTypeLookupTest, CrossScopeSameGenNameAndCrossMapShadowing) {
  const std::string out = RunAndCaptureStdout(R"(
module leaf;
  logic [3:0] s;
  logic [1:0][7:0] v;
  generate
    if (1) begin : gen_wrap
      logic [15:0] s;
      logic [3:0][7:0] v;
      initial begin
        s = 16'hBEEF;
        v[0] = 8'hEE;
      end
    end
  endgenerate
  initial begin
    s = 4'hA;
    v[0] = 8'h42;
    v[1] = 8'h99;
  end
endmodule

module top;
  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
  } pair_t;

  // Outer fixed array shadowed by inner generate-local queue,
  // outer queue shadowed by inner generate-local fixed array,
  // and outer fixed array shadowed by inner generate-local packed vector.
  logic [3:0] q [0:1];
  logic [3:0] m [$];
  logic [3:0] x [0:1];

  generate
    if (1) begin : gen_wrap
      pair_t q [$];
      pair_t m [0:1];
      logic [7:0] x;
      leaf u_leaf();
      initial begin
        int q_sum;
        string q_fmt;
        q.push_back('{a: 8'd11, b: 8'd22});
        q.push_back('{a: 8'd3, b: 8'd4});
        m[0] = '{a: 8'd33, b: 8'd44};
        m[1] = '{a: 8'd55, b: 8'd66};
        x = 8'b1010_0101;
        q_sum = 0;
        foreach (q[i]) begin
          q_sum += int'(q[i].a) + int'(q[i].b);
        end
        q_fmt = $sformatf("%p", q);
        #1;
        $display("LEAF_SZ=%0d LEAF_V0=%02h", $size(u_leaf.s), u_leaf.v[0]);
        $display("Q_SZ=%0d Q0=%0d_%0d M_SZ=%0d M1=%0d_%0d",
                 q.size(), q[0].a, q[0].b, $size(m), m[1].a, m[1].b);
        $display("Q_SUM=%0d Q_FMT=%s X0=%0d", q_sum, q_fmt, x[0]);
      end
    end
  endgenerate
endmodule
)");
  EXPECT_NE(out.find("LEAF_SZ=4 LEAF_V0=42"), std::string::npos) << out;
  EXPECT_NE(out.find("Q_SZ=2 Q0=11_22 M_SZ=2 M1=55_66"), std::string::npos) << out;
  EXPECT_NE(out.find("Q_SUM=40"), std::string::npos) << out;
  EXPECT_NE(out.find("Q_FMT='{"), std::string::npos) << out;
  EXPECT_NE(out.find("X0=1"), std::string::npos) << out;
}

// =============================================================================
// 2. Signed typedef element of packed arrays (IEEE 1800-2023 §7.4.1)
// =============================================================================

TEST(SignedPackedArrayElemTest, OneDimTwoDimNestedTypedefAndLogicSigned) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  typedef logic signed [7:0] s8_t;
  typedef s8_t [3:0] row_t;

  s8_t [3:0] a;
  s8_t [1:0][3:0] b;
  logic signed [3:0][7:0] c;
  row_t [1:0] d;

  localparam s8_t [3:0] LP_A = {8'shf0, 8'sh05, 8'shf0, 8'sh01};
  localparam bit LP_GE = (0 >= LP_A[1]);
  localparam bit LP_WHOLE_POS = (LP_A > 0);

  initial begin
    int i;
    a[0] = 8'sd5;
    a[1] = -8'sd16;
    a[2] = -8'sd3;
    a[3] = -8'sd1;
    i = 1;

    // 1D signed typedef packed array: element signed, whole unsigned, part-select unsigned
    $display("A_CONST_GE=%0d A_DYN_GE=%0d A_INT=%0d A_WHOLE_POS=%0d A_PART_POS=%0d A_BIT_POS=%0d",
             (0 >= a[1]), (0 >= a[i]), int'(a[i]), (a > 0), (a[2:1] > 0), (a[1][7] > 0));

    // Compound arithmetic right shift on signed packed array element
    a[i] >>>= 1;
    $display("A_ASR=%0d A_ASR_HEX=%02h", int'(a[i]), a[i]);

    // 2D s8_t [1:0][3:0]: b[0] unsigned, b[0][1] signed, b[0][1][7] unsigned
    b[0][3] = -8'sd1;
    b[0][2] = 8'sd2;
    b[0][1] = -8'sd16;
    b[0][0] = 8'sd1;
    $display("B_ROW_POS=%0d B_ELEM_NEG=%0d B_BIT_POS=%0d",
             (b[0] > 0), (0 >= b[0][1]), (b[0][1][7] > 0));

    // Nested typedef row_t [1:0]: d[0] unsigned, d[0][1] signed, d[0][1][7] unsigned
    d[0] = '0;
    d[0][3] = -8'sd1;
    d[0][1] = -8'sd16;
    $display("D_ROW_POS=%0d D_ELEM_NEG=%0d D_BIT_POS=%0d",
             (d[0] > 0), (0 >= d[0][1]), (d[0][1][7] > 0));

    // logic signed [3:0][7:0]: whole c is signed, element c[i] is unsigned
    c[3] = 8'h80;
    c[2] = 8'h00;
    c[1] = 8'hf0;
    c[0] = 8'h01;
    $display("C_WHOLE_NEG=%0d C_ELEM_POS=%0d C_ELEM_GE0=%0d",
             (c < 0), (c[i] > 0), (0 >= c[i]));

    $display("LP_GE=%0d LP_WHOLE_POS=%0d", LP_GE, LP_WHOLE_POS);
  end
endmodule
)");
  EXPECT_NE(out.find("A_CONST_GE=1 A_DYN_GE=1 A_INT=-16 A_WHOLE_POS=1 A_PART_POS=1 A_BIT_POS=1"),
            std::string::npos)
      << out;
  EXPECT_NE(out.find("A_ASR=-8 A_ASR_HEX=f8"), std::string::npos) << out;
  EXPECT_NE(out.find("B_ROW_POS=1 B_ELEM_NEG=1 B_BIT_POS=1"), std::string::npos) << out;
  EXPECT_NE(out.find("D_ROW_POS=1 D_ELEM_NEG=1 D_BIT_POS=1"), std::string::npos) << out;
  EXPECT_NE(out.find("C_WHOLE_NEG=1 C_ELEM_POS=1 C_ELEM_GE0=0"), std::string::npos) << out;
  EXPECT_NE(out.find("LP_GE=1 LP_WHOLE_POS=1"), std::string::npos) << out;
}

TEST(SignedPackedArrayElemTest, PackedStructFieldOfSignedTypedefArray) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  typedef logic signed [7:0] s8_t;
  typedef struct packed {
    logic [7:0] hdr;
    s8_t [3:0] lanes;
  } frame_t;

  frame_t f;
  initial begin
    int idx;
    idx = 2;
    f.hdr = 8'h55;
    f.lanes[3] = -8'sd1;
    f.lanes[2] = -8'sd16;
    f.lanes[1] = 8'sd7;
    f.lanes[0] = 8'sd0;
    $display("F_LANES_POS=%0d F_ELEM_NEG=%0d F_INT=%0d",
             (f.lanes > 0), (0 >= f.lanes[idx]), int'(f.lanes[idx]));
    f.lanes[idx] >>>= 1;
    $display("F_ASR=%0d F_HEX=%02h", int'(f.lanes[idx]), f.lanes[idx]);
  end
endmodule
)");
  EXPECT_NE(out.find("F_LANES_POS=1 F_ELEM_NEG=1 F_INT=-16"), std::string::npos) << out;
  EXPECT_NE(out.find("F_ASR=-8 F_HEX=f8"), std::string::npos) << out;
}

TEST(SignedPackedArrayElemTest, IntByteStructSignedPackedArraysAndTypeOp) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  typedef logic signed [7:0] s8_t;
  typedef bit signed bit_t;

  s8_t [3:0] a;
  int [3:0] ia;
  struct packed signed { logic [7:0] x; } [3:0] sa;
  bit_t [3:0] s1a;

  type(a[0]) ta0;
  type(a[2:1][0]) ta_sl0;
  type(ia[0]) tia0;

  initial begin
    ia[3] = -1;
    ia[2] = 0;
    ia[1] = -40;
    ia[0] = 5;

    sa[3] = -8'sd1;
    sa[2] = 8'sd0;
    sa[1] = -8'sd12;
    sa[0] = 8'sd3;

    s1a = 4'b1010;
    ta0 = -8'sd9;
    ta_sl0 = -8'sd7;
    tia0 = -32'sd100;

    $display("IA_WHOLE_POS=%0d IA_ELEM_NEG=%0d", (ia > 0), (0 >= ia[1]));
    $display("SA_WHOLE_POS=%0d SA_ELEM_NEG=%0d", (sa > 0), (0 >= sa[1]));
    $display("S1A_WHOLE_POS=%0d S1A_ELEM_NEG=%0d", (s1a > 0), (s1a[1] < 0));
    $display("TYPE_OP=%0d_%0d_%0d", (ta0 < 0), (ta_sl0 < 0), (tia0 < 0));
  end
endmodule
)");
  EXPECT_NE(out.find("IA_WHOLE_POS=1 IA_ELEM_NEG=1"), std::string::npos) << out;
  EXPECT_NE(out.find("SA_WHOLE_POS=1 SA_ELEM_NEG=1"), std::string::npos) << out;
  EXPECT_NE(out.find("S1A_WHOLE_POS=1 S1A_ELEM_NEG=1"), std::string::npos) << out;
  EXPECT_NE(out.find("TYPE_OP=1_1_1"), std::string::npos) << out;
}

TEST(SignedPackedArrayElemTest, UnpackedArrayOfPackedArrayAndStaticEval) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  typedef logic signed [7:0] s8_t;

  s8_t [3:0] mem [0:7];
  logic [7:0] u [0:3];

  localparam s8_t [3:0] LP_A = {8'shf0, 8'sh05, -8'sd16, 8'sh01};
  localparam string LP_FMT = $psprintf("%0d", LP_A[1]);

  initial begin
    mem[0] = '0;
    mem[0][1] = -8'sd16;
    $display("MEM_GE=%0d MEM_INT=%0d MEM_BIT_POS=%0d",
             (0 >= mem[0][1]), int'(mem[0][1]), (mem[0][1][7] > 0));
    mem[0][1] >>>= 1;
    $display("MEM_ASR=%0d MEM_HEX=%02h", int'(mem[0][1]), mem[0][1]);

    u[0] = 8'hA5;
    u[0][2] = 1'b0;
    $display("U0=%02h U0_BIT7=%0d", u[0], u[0][7]);
    $display("LP_FMT=%s", LP_FMT);
  end
endmodule
)");
  EXPECT_NE(out.find("MEM_GE=1 MEM_INT=-16 MEM_BIT_POS=1"), std::string::npos) << out;
  EXPECT_NE(out.find("MEM_ASR=-8 MEM_HEX=f8"), std::string::npos) << out;
  EXPECT_NE(out.find("U0=a1 U0_BIT7=1"), std::string::npos) << out;
  EXPECT_NE(out.find("LP_FMT=-16"), std::string::npos) << out;
}

#ifdef SVPP_HAS_CRAVE
TEST(SignedPackedArrayElemTest, CrvSignedPackedArrayElementConstraint) {
  const std::string out = RunAndCaptureStdout(
      R"(
module top;
  typedef logic signed [7:0] s8_t;

  class Packet;
    rand s8_t [3:0] a;
    constraint c_sign {
      a[1] < 0;
      a[0] > 0;
    }
  endclass

  s8_t [3:0] mod_a;

  initial begin
    Packet p;
    int ok1, ok2;
    p = new();
    ok1 = p.randomize();
    ok2 = std::randomize(mod_a) with { mod_a[1] < 0; mod_a[0] > 0; };
    $display("CRV_CLS=%0d_%0d_%0d CRV_STD=%0d_%0d_%0d",
             ok1, (p.a[1] < 0), (p.a[0] > 0),
             ok2, (mod_a[1] < 0), (mod_a[0] > 0));
  end
endmodule
)",
      {}, /*enable_crv=*/true);
  EXPECT_NE(out.find("CRV_CLS=1_1_1 CRV_STD=1_1_1"), std::string::npos) << out;
}
#endif

// =============================================================================
// 3. SVA action block `%m` / `%t` hierarchy scope binding
// =============================================================================

TEST(SvaScopeBindingTest, ConcurrentMultiClkDeferredTaskAndTimescale) {
  const std::string out = RunAndCaptureStdout(R"(
`timescale 1ns/1ps

module sibling_noise(input logic clk);
  task automatic noise_task();
    $display("NOISE=%m");
  endtask
  always @(posedge clk) begin
    noise_task();
  end
endmodule

module child_unit(input logic clk_a, input logic clk_b, input logic req, input logic ack);
  timeunit 1ps;
  timeprecision 1ps;

  task automatic log_fail();
    $display("TASK_M=%m");
  endtask

  task automatic run_def_in_task();
    assert #0 (0) else begin
      $display("DEF_TASK_M=%m");
    end
  endtask

  a_pass: assert property (@(posedge clk_a) req |-> ack)
    $display("PASS_M=%m T=%0t", $time);
  else begin
    log_fail();
    $display("FAIL_M=%m");
  end

  a_mc: assert property (@(posedge clk_a) req |-> @(posedge clk_b) ack)
    $display("MC_PASS_M=%m");
  else
    $display("MC_FAIL_M=%m");

  initial begin
    #2000;
    assert #0 (0) else begin
      $display("DEF_MOD_M=%m");
    end
    run_def_in_task();
  end
endmodule

module top;
  logic clk_a = 0;
  logic clk_b = 0;
  logic req = 0;
  logic ack = 0;

  child_unit u_child(.clk_a(clk_a), .clk_b(clk_b), .req(req), .ack(ack));
  sibling_noise u_noise(.clk(clk_a));

  initial begin
    #5;
    req = 1;
    ack = 1;
    #5;
    clk_a = 1;
    #2;
    clk_b = 1;
    #3;
    clk_a = 0;
    clk_b = 0;
    req = 1;
    ack = 0;
    #5;
    clk_a = 1;
    #2;
    clk_b = 1;
    #5;
    $finish;
  end
endmodule
)");
  EXPECT_NE(out.find("NOISE=top.u_noise.noise_task"), std::string::npos) << out;
  // child_unit has timeunit 1ps while top has 1ns: at t=10ns, child's $time is 10000ps.
  // IEEE 1800-2023 §16.14 / §21.2.1.6: named assertion action blocks include the assertion label.
  EXPECT_NE(out.find("PASS_M=top.u_child.a_pass T=10000"), std::string::npos) << out;
  EXPECT_NE(out.find("TASK_M=top.u_child.log_fail"), std::string::npos) << out;
  EXPECT_NE(out.find("FAIL_M=top.u_child.a_pass"), std::string::npos) << out;
  EXPECT_NE(out.find("MC_PASS_M=top.u_child.a_mc"), std::string::npos) << out;
  EXPECT_NE(out.find("MC_FAIL_M=top.u_child.a_mc"), std::string::npos) << out;
  EXPECT_NE(out.find("DEF_MOD_M=top.u_child"), std::string::npos) << out;
  EXPECT_NE(out.find("DEF_TASK_M=top.u_child.run_def_in_task"), std::string::npos) << out;
}

// =============================================================================
// 4. `$psprintf` legacy alias (runtime, compile-time localparam, elab parameter)
// =============================================================================

TEST(PsprintfAliasTest, RuntimeCompileTimeAndElabTime) {
  const std::string out = RunAndCaptureStdout(R"(
module sub #(
  parameter int ID = 3,
  parameter string LABEL = $psprintf("sub_%0d", ID)
);
  localparam string LP_STR = $psprintf("%s_hex_%02x", LABEL, 8'h2a);
  initial begin
    $display("PARAM=%s LP=%s", LABEL, LP_STR);
  end
endmodule

module top;
  typedef struct packed {
    logic [7:0] x;
    logic [7:0] y;
  } pair_t;

  sub #(.ID(7)) u_def();
  sub #(.ID(9), .LABEL($psprintf("ovr_%0d", 9))) u_ovr();

  initial begin
    pair_t p;
    int arr [0:1];
    string s1, s2, s3;
    p = '{x: 8'd11, y: 8'd22};
    arr[0] = 100;
    arr[1] = 200;
    s1 = $psprintf("val=%0d hex=%04h tag=%s", 42, 16'hBEEF, "ok");
    s2 = $psprintf("pair=%p", p);
    s3 = $psprintf("arr=%p", arr);
    #1;
    $display("RT1=%s", s1);
    $display("RT2=%s", s2);
    $display("RT3=%s", s3);
  end
endmodule
)");
  EXPECT_NE(out.find("PARAM=sub_7 LP=sub_7_hex_2a"), std::string::npos) << out;
  EXPECT_NE(out.find("PARAM=ovr_9 LP=ovr_9_hex_2a"), std::string::npos) << out;
  EXPECT_NE(out.find("RT1=val=42 hex=beef tag=ok"), std::string::npos) << out;
  EXPECT_NE(out.find("RT2=pair='{x:11, y:22}"), std::string::npos) << out;
  EXPECT_NE(out.find("RT3=arr='{100, 200}"), std::string::npos) << out;
}

// =============================================================================
// 5. Structural lock-down regressions (generate UDP, cross-scope types, SVA overlay)
// =============================================================================

TEST(GeneratePrefixedTypeLookupTest, UdpInstanceInsideGenerateBlockUsesLocalWires) {
  const std::string out = RunAndCaptureStdout(R"(
primitive lane_and2(output y, input a, input b);
  table
    0 0 : 0;
    0 1 : 0;
    1 0 : 0;
    1 1 : 1;
  endtable
endprimitive

module top;
  logic [1:0] in_a, in_b;
  logic [1:0] out_y;
  genvar g;
  generate
    for (g = 0; g < 2; g = g + 1) begin : gen_lane
      wire la, lb, ly;
      assign la = in_a[g];
      assign lb = in_b[g];
      lane_and2 u_and(ly, la, lb);
      assign out_y[g] = ly;
    end
  endgenerate

  initial begin
    in_a = 2'b11;
    in_b = 2'b01;
    #5;
    $display("UDP_GEN_0=%b", out_y);
    in_b = 2'b10;
    #5;
    $display("UDP_GEN_1=%b", out_y);
    in_b = 2'b11;
    #5;
    $display("UDP_GEN_2=%b", out_y);
  end
endmodule
)");
  EXPECT_NE(out.find("UDP_GEN_0=01"), std::string::npos) << out;
  EXPECT_NE(out.find("UDP_GEN_1=10"), std::string::npos) << out;
  EXPECT_NE(out.find("UDP_GEN_2=11"), std::string::npos) << out;
}

TEST(GeneratePrefixedTypeLookupTest, CrossScopeSignalTypeLookupForQueueLiteralAndPackedArray) {
  const std::string out = RunAndCaptureStdout(R"(
module holder;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } item_t;
  item_t q[$];
  logic [3:0][7:0] lanes;

  task automatic dump();
    $display("XMR_Q=%0d_%02h_%02h_%02h_%02h",
             q.size(), q[0].hi, q[0].lo, q[1].hi, q[1].lo);
  endtask
endmodule

module top;
  holder u_h();

  initial begin
    u_h.q = '{ '{hi: 8'h12, lo: 8'h34}, '{hi: 8'hAB, lo: 8'hCD} };
    u_h.lanes = '0;
    u_h.lanes[2] = 8'h5A;
    u_h.lanes[1] = 8'hC3;
    #1;
    u_h.dump();
    $display("XMR_LANES=%02h_%02h", u_h.lanes[2], u_h.lanes[1]);
  end
endmodule
)");
  EXPECT_NE(out.find("XMR_Q=2_12_34_ab_cd"), std::string::npos) << out;
  EXPECT_NE(out.find("XMR_LANES=5a_c3"), std::string::npos) << out;
}

TEST(SvaScopeBindingTest, PastBitSliceAndUvmHdlReadHonorSvaOverlay) {
  // Part A: Sparse SVA overlay (`sva_read_overlay_ != nullptr`, no full fallback) reading 1-bit
  // slices via `ReadEffectiveBitWithOverlay` (including distinct current vs `$past` values and
  // out-of-bounds bit select returning `1'bx`).
  const std::string out_bit = RunAndCaptureStdout(R"(
module top;
  logic clk = 0;
  logic en = 0;
  logic [7:0] bus = 8'b0000_0100;
  logic [3:0] oob_idx = 4'd9;

  a_past_bit: assert property (@(posedge clk) en |-> (bus[2] === 1'b0 &&
                                                      $past(bus[2]) === 1'b1 &&
                                                      $past(bus[0]) === 1'b0 &&
                                                      $past(bus[oob_idx]) === 1'bx)) begin
    if (en) $display("PAST_BIT_PASS=1");
  end else
    $display("PAST_BIT_PASS=0");

  initial begin
    #5 clk = 1;
    #5 clk = 0;
    en = 1;
    bus = 8'b0000_0001;
    #5 clk = 1;
    #5 clk = 0;
    en = 0;
    #5 $finish;
  end
endmodule
)");
  EXPECT_NE(out_bit.find("PAST_BIT_PASS=1"), std::string::npos) << out_bit;
  EXPECT_EQ(out_bit.find("PAST_BIT_PASS=0"), std::string::npos) << out_bit;

  // Part B: `uvm_hdl_read` (both signal and unpacked array element) inside `$past(...)` sees the
  // prior-cycle SVA snapshot instead of post-Active mutated state.
  const std::string out_hdl = RunAndCaptureStdout(R"(
module top;
  import "DPI-C" function int uvm_hdl_read(string path, output logic [31:0] value);

  logic clk = 0;
  logic en = 0;
  logic [7:0] reg_val = 8'h11;
  logic [7:0] mem [0:1];

  function automatic bit check_hdl_sampled();
    logic [31:0] rv, mv;
    int ok1, ok2;
    ok1 = uvm_hdl_read("top.reg_val", rv);
    ok2 = uvm_hdl_read("top.mem[0]", mv);
    return (ok1 != 0) && (ok2 != 0) && (rv[7:0] == 8'h11) && (mv[7:0] == 8'h22);
  endfunction

  always @(posedge clk) begin
    if (en) begin
      reg_val = 8'h99;
      mem[0] = 8'h88;
    end
  end

  a_hdl_overlay: assert property (@(posedge clk) en |-> $past(check_hdl_sampled())) begin
    if (en) $display("HDL_OVERLAY_PASS=1");
  end else
    $display("HDL_OVERLAY_PASS=0");

  initial begin
    mem[0] = 8'h22;
    mem[1] = 8'h33;
    #5 clk = 1;
    #5 clk = 0;
    reg_val = 8'h55;
    mem[0] = 8'h66;
    en = 1;
    #5 clk = 1;
    #5 clk = 0;
    en = 0;
    #5 $finish;
  end
endmodule
)");
  EXPECT_NE(out_hdl.find("HDL_OVERLAY_PASS=1"), std::string::npos) << out_hdl;
  EXPECT_EQ(out_hdl.find("HDL_OVERLAY_PASS=0"), std::string::npos) << out_hdl;
}

TEST(SvaScopeBindingTest, SampledPreponedContainersStringsAndArrays) {
  const std::string out = RunAndCaptureStdout(R"(
interface str_if;
  string s = "vif_init";
endinterface

module top;
  str_if u_if();
  logic [7:0] uarr [0:1];
  int q [$];
  int da [];
  int aa [string];
  string s = "init";
  logic [7:0] samp_arr;
  int samp_q0, samp_qlast, samp_da0, samp_aa;
  int samp_qsz, samp_qsum, samp_qbits, samp_aa_ex, samp_qsl0, samp_auto;
  string samp_s, samp_vif_s;
  initial begin
    automatic virtual str_if vif = u_if;
    automatic int auto_q [$];
    automatic int sub_q [$];
    auto_q.push_back(7);
    uarr[0] = 8'hAA; uarr[1] = 8'hBB;
    q.push_back(10); q.push_back(20);
    da = new[2]; da[0] = 30; da[1] = 40;
    aa["k"] = 50;
    #5;
    uarr[1] = 8'hCC;
    q[0] = 99; q.push_back(88);
    da[0] = 77;
    aa["k"] = 66; aa["new_k"] = 1;
    s = "mut";
    vif.s = "vif_mut";
    auto_q[0] = 42;
    samp_arr   = $sampled(uarr[1]);
    samp_q0    = $sampled(q[0]);
    samp_qlast = $sampled(q[$]);
    samp_da0   = $sampled(da[0]);
    samp_aa    = $sampled(aa["k"]);
    samp_s     = $sampled(s);
    samp_vif_s = $sampled(vif.s);
    samp_qsz   = $sampled(q.size());
    samp_qsum  = $sampled(q.sum());
    samp_qbits = $sampled($bits(q));
    samp_aa_ex = $sampled(aa.exists("new_k"));
    sub_q      = $sampled(q[0:1]);
    samp_qsl0  = sub_q[0];
    samp_auto  = $sampled(auto_q[0]);
    $display("SAMP arr=%h q0=%0d ql=%0d da0=%0d aa=%0d s=%s vs=%s sz=%0d sum=%0d bits=%0d ex=%0d sl0=%0d auto=%0d",
             samp_arr, samp_q0, samp_qlast, samp_da0, samp_aa, samp_s, samp_vif_s,
             samp_qsz, samp_qsum, samp_qbits, samp_aa_ex, samp_qsl0, samp_auto);
    $finish;
  end
endmodule
)");
  EXPECT_NE(out.find("SAMP arr=bb q0=10 ql=20 da0=30 aa=50 s=init vs=vif_init sz=2 sum=30 bits=64 "
                     "ex=0 sl0=10 auto=42"),
            std::string::npos)
      << out;
}

TEST(SvaScopeBindingTest, ActionBlockPercentMGenerateBindAndNamedBlock) {
  const std::string out = RunAndCaptureStdout(R"(
module sva_mon(input logic clk, input logic v);
  string m_bound;
  a_bound: assert property (@(posedge clk) v) begin : act_b
    m_bound = $sformatf("%m");
  end
endmodule

module dut(input logic clk, input logic v);
endmodule

module top;
  logic clk = 0, v = 1;
  string m_gen;
  dut u_dut(.clk(clk), .v(v));
  bind dut sva_mon u_mon(.clk(clk), .v(v));
  for (genvar i = 0; i < 1; i++) begin : g_lane
    a_gen: assert property (@(posedge clk) v) begin : act_g
      m_gen = $sformatf("%m");
    end
  end
  initial begin
    #5 clk = 1;
    #5 clk = 0;
    #1;
    $display("GEN=%s BIND=%s", m_gen, u_dut.u_mon.m_bound);
    $finish;
  end
endmodule
)");
  EXPECT_NE(out.find("GEN=top.g_lane[0].a_gen.act_g BIND=top.u_dut.u_mon.a_bound.act_b"),
            std::string::npos)
      << out;
}

TEST(SvaScopeBindingTest, DisableIffLiveOnlyMultiClkAndArrayElementAbort) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  logic clk1 = 0, clk2 = 0, rst = 1, req = 0, ack = 0;
  logic rst_arr [0:1];
  int sc_fail = 0, mc_fail = 0, arr_fail = 0;
  a_deassert: assert property (@(posedge clk1) disable iff (rst) req |-> ack)
    else sc_fail++;
  a_mc_async: assert property (@(posedge clk1) disable iff (rst) req |-> @(posedge clk2) ack)
    else mc_fail++;
  a_arr_async: assert property (@(posedge clk1) disable iff (rst_arr[1]) req |=> ack)
    else arr_fail++;
  initial begin
    rst_arr[0] = 0; rst_arr[1] = 0;
    #4 req = 1; ack = 0;
    #1;
    rst = 0;
    clk1 = 1;
    #1 rst_arr[1] = 1;
    #1 rst_arr[1] = 0;
    #3 clk1 = 0;
    #5 clk1 = 1;
    #1 rst = 1;
    #1 rst = 0;
    #3 clk2 = 1;
    #5;
    $display("DIS sc=%0d mc=%0d arr=%0d", sc_fail, mc_fail, arr_fail);
    $finish;
  end
endmodule
)");
  // Cycle 1 (t=5): rst=0 active-deassert -> a_deassert fails (sc=1), a_arr_async starts and is
  // asynchronously aborted by rst_arr[1] pulse at t=6 (arr=0 on cycle 2).
  // Cycle 2 (t=15): a_deassert fails again (sc=2), a_mc_async starts and is asynchronously
  // aborted by rst pulse at t=16 before clk2 at t=20 (mc=0).
  EXPECT_NE(out.find("DIS sc=2 mc=0 arr=0"), std::string::npos) << out;
}

TEST(SvaScopeBindingTest, StrongUnboundedEndOfSimAndNestedDedup) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  logic clk1 = 0, clk2 = 0, rst = 0, dis_mc = 0, req = 0, ack = 0, a = 1, b = 0;
  int sc_strong_fail = 0, mc_strong_fail = 0, weak_fail = 0, mc_dis_fail = 0, dedup_pass = 0;
  a_sc_strong: assert property (@(posedge clk1) disable iff (rst) req |-> strong(##[1:$] ack))
    else sc_strong_fail++;
  a_mc_strong: assert property (@(posedge clk1) disable iff (rst) req |-> @(posedge clk2) strong(##[1:$] ack))
    else mc_strong_fail++;
  a_weak_ok: assert property (@(posedge clk1) disable iff (rst) req |-> weak(##[1:$] ack))
    else weak_fail++;
  a_mc_dis: assert property (@(posedge clk1) disable iff (dis_mc) req |-> @(posedge clk2) strong(##[1:$] ack))
    else mc_dis_fail++;
  c_nested: cover property (@(posedge clk1) req ##[0:$] (a ##[1:$] b))
    dedup_pass++;
  initial begin
    #4 req = 1;
    #1 clk1 = 1;
    #1 dis_mc = 1;
    #1 dis_mc = 0;
    #3 clk1 = 0; req = 0;
    for (int i = 0; i < 40; ++i) begin
      #5 clk1 = 1;
      #5 clk1 = 0;
    end
    b = 1;
    #5 clk1 = 1;
    #5 clk1 = 0;
    #5 clk2 = 1;
    #5 clk2 = 0;
    #5 $finish;
  end
  final begin
    $display("STRONG sc=%0d mc=%0d weak=%0d mcdis=%0d dedup=%0d",
             sc_strong_fail, mc_strong_fail, weak_fail, mc_dis_fail, dedup_pass);
  end
endmodule
)");
  EXPECT_NE(out.find("STRONG sc=1 mc=1 weak=0 mcdis=0 dedup=1"), std::string::npos) << out;
}

// =============================================================================
// 5. S-7: Package/block typedef unpacked dims & sparse SimDesign::signal_packed_dims
// =============================================================================

TEST(PackageTypedefUnpackedDimsTest, GlobalVarsFixedQueueDynAssocAndCrossPkgParam) {
  const std::string out = RunAndCaptureStdout(R"(
typedef int unit_q_t[$];
unit_q_t u_q;

package pkg_a;
  localparam int N = 4;
  localparam int M = 3;
  typedef int arr4_t[N];
  typedef arr4_t alias4_t;
  typedef int q_t[$:M];
  typedef q_t alias_q_t;
  typedef alias_q_t alias2_q_t;
  typedef int aa_t[string];
  typedef int da_t[];

  arr4_t g_arr;
  alias4_t g_alias;
  q_t g_q;
  alias2_q_t g_aq;
  alias2_q_t g_aq_arr[2];
  aa_t g_aa;
  da_t g_da;
endpackage

package pkg_b;
  localparam int N = 99;
  localparam int M = 99;
  pkg_a::arr4_t g_cross;
  pkg_a::q_t g_cross_q;
  pkg_a::alias2_q_t g_cross_aq;
  pkg_a::alias2_q_t g_cross_aq_arr[2];
endpackage

module top;
  import pkg_a::*;

  initial begin
    int k;
    g_arr[0] = 11;
    g_arr[3] = 44;
    g_alias[2] = 22;
    pkg_b::g_cross[3] = 88;
    for (k = 0; k < 6; ++k) begin
      g_q.push_back(k);
      g_aq.push_back(k);
      g_aq_arr[1].push_back(k);
      pkg_b::g_cross_q.push_back(k);
      pkg_b::g_cross_aq.push_back(k);
      pkg_b::g_cross_aq_arr[0].push_back(k);
    end
    g_aa["hi"] = 77;
    g_da = new[3];
    g_da[2] = 55;
    u_q.push_back(66);
    $display("ARR=%0d,%0d,%0d ALIAS=%0d,%0d CROSS=%0d,%0d Q=%0d,%0d,%0d,%0d,%0d,%0d AA=%0d DA=%0d,%0d UQ=%0d",
             $size(g_arr), g_arr[0], g_arr[3], $size(g_alias), g_alias[2],
             $size(pkg_b::g_cross), pkg_b::g_cross[3], g_q.size(), g_aq.size(),
             g_aq_arr[1].size(), pkg_b::g_cross_q.size(), pkg_b::g_cross_aq.size(),
             pkg_b::g_cross_aq_arr[0].size(), g_aa["hi"], g_da.size(), g_da[2], u_q[0]);
  end
endmodule
)");
  EXPECT_NE(
      out.find("ARR=4,11,44 ALIAS=4,22 CROSS=4,88 Q=4,4,4,4,4,4 AA=77 DA=3,55 UQ=66"),
      std::string::npos)
      << out;

  // Fixed-size typedef unpacked array in `$unit` must be diagnosed rather than dropped to scalar.
  const std::string kBadUnit = R"(
typedef int unit_arr4_t[4];
unit_arr4_t u_bad;
module top;
endmodule
)";
  auto bad = frontend::CompileStringWithDiagnostics("bad_unit_td_arr.sv", std::string(kBadUnit));
  EXPECT_TRUE(bad.diagnostics.HasErrors());

  // Class inside a package with class-local typedef associative array (`foreach` target, like
  // `uvm_spell_chkr::tab_t`) and class-local typedef alias -> package bounded-queue typedef.
  const std::string out_pkg_cls = RunAndCaptureStdout(R"(
package spell_pkg;
  localparam int CAP = 2;
  typedef int bq_t[$:CAP];

  class checker_c #(type T = int);
    typedef T tab_t[string];
    typedef bq_t local_bq_t;
    static function int count_keys(ref tab_t strtab);
      int n;
      local_bq_t lq;
      n = 0;
      foreach (strtab[key]) begin
        n += strtab[key];
      end
      lq.push_back(1);
      lq.push_back(2);
      lq.push_back(3);
      lq.push_back(4);
      return n * 10 + lq.size();
    endfunction
  endclass
endpackage

module top;
  import spell_pkg::*;
  initial begin
    int m[string];
    m["a"] = 2;
    m["b"] = 5;
    $display("SPELL=%0d", checker_c#(int)::count_keys(m));
  end
endmodule
)");
  EXPECT_NE(out_pkg_cls.find("SPELL=73"), std::string::npos) << out_pkg_cls;
}

TEST(PackageTypedefUnpackedDimsTest, ForeignPkgBoundedQueueIsolationInBlockAndClass) {
  const std::string out = RunAndCaptureStdout(R"(
package pkg_q;
  localparam int M = 3;
  typedef int bq_t[$:M];
endpackage

class shadow_cls;
  localparam int M = 99;
  static function int arg_cap(input pkg_q::bq_t aq);
    int k;
    for (k = 0; k < 8; ++k) begin
      aq.push_back(k);
    end
    return aq.size();
  endfunction
  static function int run_method();
    int k;
    pkg_q::bq_t cq;
    begin : inner_var_shadow
      int M;
      pkg_q::bq_t vq;
      M = 50;
      for (k = 0; k < 8; ++k) begin
        cq.push_back(k);
        vq.push_back(k);
      end
      return cq.size() * 10 + vq.size() + (M == 50 ? 0 : 1000);
    end
  endfunction
endclass

module top;
  // Note: intentionally does NOT `import pkg_q::*`.
  initial begin
    int k;
    int s1, s2, s3;
    begin : plain_foreign
      pkg_q::bq_t q;
      for (k = 0; k < 8; ++k) begin
        q.push_back(k);
      end
      s1 = q.size();
    end
    begin : var_shadow
      int M;
      pkg_q::bq_t q;
      M = 77;
      for (k = 0; k < 8; ++k) begin
        q.push_back(k);
      end
      s2 = q.size();
    end
    begin : lp_shadow
      localparam int M = 99;
      pkg_q::bq_t q;
      for (k = 0; k < 8; ++k) begin
        q.push_back(k);
      end
      s3 = q.size();
    end
    begin : arg_check
      pkg_q::bq_t empty_q;
      $display("ISO=%0d,%0d,%0d,%0d,%0d", s1, s2, s3, shadow_cls::run_method(),
               shadow_cls::arg_cap(empty_q));
    end
  end
endmodule
)");
  EXPECT_NE(out.find("ISO=4,4,4,44,4"), std::string::npos) << out;
}

TEST(PackageTypedefUnpackedDimsTest, ForeignPkgReturnStaticAndInstanceClassFields) {
  const std::string out = RunAndCaptureStdout(R"(
package pk_q;
  localparam int M = 3;
  typedef int bq_t[$:M];
endpackage

package pk_arr;
  localparam int N = 4;
  typedef int arr4_t[N];
endpackage

// Non-importing `$unit` classes (no `import pk_q::*;` / `import pk_arr::*;`).
class plain_holder_c;
  static pk_arr::arr4_t sarr;
  pk_q::bq_t q_fld;
  pk_q::bq_t qa_fld[2];
  pk_arr::arr4_t arr_fld;
endclass

// Parameter-shadowing `$unit` class (`M = 99`, `N = 99`).
class shadow_holder_c;
  localparam int M = 99;
  localparam int N = 99;
  static pk_arr::arr4_t sarr;
  pk_q::bq_t q_fld;
  pk_q::bq_t qa_fld[2];
  pk_arr::arr4_t arr_fld;

  static function pk_q::bq_t make_cls_q();
    int k;
    for (k = 0; k < 8; ++k) begin
      make_cls_q.push_back(k);
    end
  endfunction
endclass

module top;
  // Intentionally does NOT import `pk_q` or `pk_arr`.
  function automatic pk_q::bq_t make_mod_q();
    int k;
    for (k = 0; k < 8; ++k) begin
      make_mod_q.push_back(k);
    end
  endfunction

  initial begin
    int k;
    pk_q::bq_t mq;
    pk_q::bq_t cq;
    plain_holder_c ph;
    shadow_holder_c sh;

    mq = make_mod_q();
    cq = shadow_holder_c::make_cls_q();

    plain_holder_c::sarr[0] = 11;
    plain_holder_c::sarr[3] = 44;
    shadow_holder_c::sarr[0] = 22;
    shadow_holder_c::sarr[3] = 88;

    ph = new();
    sh = new();
    for (k = 0; k < 8; ++k) begin
      ph.q_fld.push_back(k);
      ph.qa_fld[1].push_back(k);
      sh.q_fld.push_back(k);
      sh.qa_fld[1].push_back(k);
    end
    ph.arr_fld[3] = 55;
    sh.arr_fld[3] = 66;

    $display("RET=%0d,%0d SARR=%0d,%0d,%0d,%0d,%0d,%0d",
             mq.size(), cq.size(),
             $size(plain_holder_c::sarr), plain_holder_c::sarr[0], plain_holder_c::sarr[3],
             $size(shadow_holder_c::sarr), shadow_holder_c::sarr[0], shadow_holder_c::sarr[3]);
    $display("INST=%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d",
             ph.q_fld.size(), ph.qa_fld[1].size(), $size(ph.arr_fld), ph.arr_fld[3],
             sh.q_fld.size(), sh.qa_fld[1].size(), $size(sh.arr_fld), sh.arr_fld[3]);
  end
endmodule
)");
  EXPECT_NE(out.find("RET=4,4 SARR=4,11,44,4,22,88"), std::string::npos) << out;
  EXPECT_NE(out.find("INST=4,4,4,55,4,4,4,66"), std::string::npos) << out;
}

TEST(BlockAndScopeTypedefUnpackedDimsTest, BindBlockArrayAndModuleInterfaceCombinedDims) {
  const std::string out = RunAndCaptureStdout(R"(
package p_arr;
  typedef struct {
    int a;
    logic [7:0] b;
  } rec_t;
  typedef rec_t rec_row_t[2];
  typedef int int4_t[4];
  typedef logic [7:0] bytes_t[2][3];
endpackage

interface my_if;
  p_arr::bytes_t if_bytes;
  p_arr::rec_row_t if_mat[3];
endinterface

module top;
  my_if u_if();
  p_arr::bytes_t mod_bytes;
  p_arr::bytes_t mod_init = '{'{8'h11, 8'h22, 8'h33}, '{8'h44, 8'h55, 8'h66}};
  p_arr::rec_row_t mod_mat[3];

  generate
    if (1) begin : g1
      p_arr::rec_row_t gen_mat[2];
    end
  endgenerate

  initial begin : blk
    typedef p_arr::rec_t local_row_t[2];
    typedef int local_int3_t[3];
    p_arr::rec_row_t blk_mat[3];
    p_arr::rec_row_t blk_row;
    local_row_t loc_row;
    local_int3_t loc_iarr;
    static p_arr::rec_row_t stat_row;
    static p_arr::int4_t stat_iarr;
    blk_mat[0][0] = '{a: 7, b: 8'h11};
    blk_mat[2][1] = '{a: 42, b: 8'hA5};
    blk_row[0] = '{a: 13, b: 8'h24};
    blk_row[1] = '{a: 14, b: 8'h35};
    loc_row[0] = '{a: 21, b: 8'h46};
    loc_row[1] = '{a: 22, b: 8'h57};
    loc_iarr[2] = 303;
    stat_row[1] = '{a: 81, b: 8'h9A};
    stat_iarr[3] = 404;
    mod_mat[2][1] = '{a: 99, b: 8'h5A};
    mod_bytes[1][2] = 8'hCC;
    u_if.if_mat[2][1] = '{a: 123, b: 8'hEE};
    u_if.if_bytes[1][2] = 8'hDD;
    g1.gen_mat[1][1] = '{a: 77, b: 8'h33};
    $display("BLK=%0d,%0d,%0d,%02h,%0d,%02h",
             $size(blk_mat, 1), $size(blk_mat, 2),
             blk_mat[0][0].a, blk_mat[0][0].b, blk_mat[2][1].a, blk_mat[2][1].b);
    $display("TDONLY=%0d,%0d,%02h LOC=%0d,%0d,%02h,%0d,%0d STAT=%0d,%0d,%02h,%0d,%0d",
             $size(blk_row), blk_row[1].a, blk_row[1].b,
             $size(loc_row), loc_row[1].a, loc_row[1].b, $size(loc_iarr), loc_iarr[2],
             $size(stat_row), stat_row[1].a, stat_row[1].b, $size(stat_iarr), stat_iarr[3]);
    $display("MOD=%0d,%0d,%0d,%02h,%02h IF=%0d,%02h,%02h GEN=%0d,%02h",
             $size(mod_mat, 1), $size(mod_mat, 2),
             mod_mat[2][1].a, mod_mat[2][1].b, mod_bytes[1][2],
             u_if.if_mat[2][1].a, u_if.if_mat[2][1].b, u_if.if_bytes[1][2],
             g1.gen_mat[1][1].a, g1.gen_mat[1][1].b);
    $display("INIT=%02h,%02h,%02h,%02h,%02h,%02h",
             mod_init[0][0], mod_init[0][1], mod_init[0][2],
             mod_init[1][0], mod_init[1][1], mod_init[1][2]);
  end
endmodule
)");
  EXPECT_NE(out.find("BLK=3,2,7,11,42,a5"), std::string::npos) << out;
  EXPECT_NE(out.find("TDONLY=2,14,35 LOC=2,22,57,3,303 STAT=2,81,9a,4,404"), std::string::npos)
      << out;
  EXPECT_NE(out.find("MOD=3,2,99,5a,cc IF=123,ee,dd GEN=77,33"), std::string::npos) << out;
  EXPECT_NE(out.find("INIT=11,22,33,44,55,66"), std::string::npos) << out;
}

TEST(SignalPackedDimsIrTest, SparsePopulationTypedefPortsPkgAndIrCacheRoundTrip) {
  const std::string kSv = R"(
package pk_pd;
  typedef logic [3:0][7:0] word4x8_t;
  typedef logic [7:0] byte_t;
  word4x8_t pkg_word;
  byte_t [1:0] pkg_b2;
  logic [7:0] pkg_1d;
endpackage

interface pd_if;
  logic [3:0][7:0] if_2d;
endinterface

class PdCls;
  static logic [2:0][7:0] cls_s2d;
endclass

module sub (
  input  logic [3:0][7:0]      p_in,
  input  logic [31:0]          p_flat,
  output logic [1:0][2:0][7:0] p_out
);
  assign p_out = {16'h0, p_in ^ p_flat};
endmodule

module top;
  logic scalar_sig;
  logic [31:0] flat_in;
  logic [3:0][7:0] parent_2d;
  logic [1:0][2:0][7:0] out_3d;
  logic [3:0][31:0] mem_2d;
  logic [0:3][1:4] asc_2d;
  pk_pd::word4x8_t td_2d;
  pk_pd::word4x8_t [1:0] td_3d;
  logic [3:0][7:0] q_2d [$];
  pd_if u_if();

  generate
    if (1) begin : g_pd
      logic [1:0][3:0] gen_2d;
    end
  endgenerate

  sub u_sub (.p_in(flat_in), .p_flat(parent_2d), .p_out(out_3d));

  function automatic logic [7:0] fn_stat(input logic [7:0] v);
    static logic [1:0][7:0] fn_s2d;
    fn_s2d[0] = v;
    return fn_s2d[0];
  endfunction

  initial begin
    static logic [3:0][7:0] blk_s2d;
    scalar_sig = 1'b1;
    flat_in = 32'h1234_5678;
    parent_2d = 32'hA5A5_5A5A;
    mem_2d[3] = 32'hDEAD_BEEF;
    asc_2d[0] = 4'hA;
    td_2d[2] = 8'h5A;
    td_3d[1][3] = 8'hC3;
    blk_s2d[1] = 8'h42;
    u_if.if_2d[0] = 8'h19;
    g_pd.gen_2d[1] = 4'hC;
    PdCls::cls_s2d[2] = 8'hEF;
    q_2d.push_back(32'h1122_3344);
    pk_pd::pkg_word[1] = 8'h77;
    pk_pd::pkg_b2[1] = 8'h99;
    pk_pd::pkg_1d = 8'h0F;
    #1;
    $display("OK=%08h,%02h,%02h,%02h",
             mem_2d[3], td_2d[2], pk_pd::pkg_word[1], fn_stat(blk_s2d[1]));
  end
endmodule
)";
  auto compiled = frontend::CompileStringWithDiagnostics("signal_packed_dims.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());
  const ir::SimDesign& design = *compiled.design;

  auto find_sig_id = [](const ir::SimDesign& d, std::string_view path) -> std::optional<SignalId> {
    if (auto sid = d.FindSignal(path); sid.has_value()) {
      return sid;
    }
    for (const ir::SimSignal& s : d.signals) {
      if (s.full_path == path) {
        return s.id;
      }
    }
    return std::nullopt;
  };
  auto find_sig_suffix = [](const ir::SimDesign& d,
                            std::string_view suffix) -> std::optional<SignalId> {
    for (const ir::SimSignal& s : d.signals) {
      if (s.full_path.ends_with(suffix)) {
        return s.id;
      }
    }
    return std::nullopt;
  };

  using Dims = std::vector<std::pair<int32_t, int32_t>>;
  auto check_dims = [&](const ir::SimDesign& d) {
    const auto expect_present_id = [&](std::optional<SignalId> sid, std::string_view label,
                                       const Dims& expected) {
      ASSERT_TRUE(sid.has_value()) << "missing signal: " << label;
      const auto it = d.signal_packed_dims.find(sid->raw);
      ASSERT_NE(it, d.signal_packed_dims.end()) << "missing signal_packed_dims for: " << label;
      EXPECT_EQ(it->second, expected) << "dim mismatch for: " << label;
    };
    const auto expect_present = [&](std::string_view path, const Dims& expected) {
      expect_present_id(find_sig_id(d, path), path, expected);
    };
    const auto expect_absent = [&](std::string_view path) {
      const auto sid = find_sig_id(d, path);
      ASSERT_TRUE(sid.has_value()) << "missing signal: " << path;
      EXPECT_EQ(d.signal_packed_dims.find(sid->raw), d.signal_packed_dims.end())
          << "expected sparse absence for 1D/scalar/HVL signal: " << path;
    };

    expect_present("top.mem_2d", Dims{{3, 0}, {31, 0}});
    expect_present("top.asc_2d", Dims{{0, 3}, {1, 4}});
    expect_present("top.td_2d", Dims{{3, 0}, {7, 0}});
    expect_present("top.td_3d", Dims{{1, 0}, {3, 0}, {7, 0}});
    expect_present("top.parent_2d", Dims{{3, 0}, {7, 0}});
    expect_present("top.u_sub.p_in", Dims{{3, 0}, {7, 0}});
    expect_present("top.u_sub.p_out", Dims{{1, 0}, {2, 0}, {7, 0}});
    expect_present("top.u_if.if_2d", Dims{{3, 0}, {7, 0}});
    expect_present("top.g_pd.gen_2d", Dims{{1, 0}, {3, 0}});
    expect_present("pk_pd::pkg_word", Dims{{3, 0}, {7, 0}});
    expect_present("pk_pd::pkg_b2", Dims{{1, 0}, {7, 0}});
    expect_present("PdCls::cls_s2d", Dims{{2, 0}, {7, 0}});
    expect_present_id(find_sig_suffix(d, "_blk_s2d"), "blk_s2d", Dims{{3, 0}, {7, 0}});
    expect_present_id(find_sig_suffix(d, ".fn_s2d"), "fn_s2d", Dims{{1, 0}, {7, 0}});

    expect_absent("top.scalar_sig");
    expect_absent("top.flat_in");
    expect_absent("top.u_sub.p_flat");
    expect_absent("top.q_2d");
    expect_absent("pk_pd::pkg_1d");

    // 1D parent -> 2D child port AND 2D parent -> 1D child port must NOT collapse together.
    const auto flat_sid = find_sig_id(d, "top.flat_in");
    const auto pin_sid = find_sig_id(d, "top.u_sub.p_in");
    const auto p2d_sid = find_sig_id(d, "top.parent_2d");
    const auto pflat_sid = find_sig_id(d, "top.u_sub.p_flat");
    ASSERT_TRUE(flat_sid.has_value());
    ASSERT_TRUE(pin_sid.has_value());
    ASSERT_TRUE(p2d_sid.has_value());
    ASSERT_TRUE(pflat_sid.has_value());
    EXPECT_NE(flat_sid->raw, pin_sid->raw);
    EXPECT_NE(p2d_sid->raw, pflat_sid->raw);
  };

  check_dims(design);

  const std::filesystem::path cache1 =
      std::filesystem::temp_directory_path() / "svpp_s7_signal_packed_dims_1.ircache";
  const std::filesystem::path cache2 =
      std::filesystem::temp_directory_path() / "svpp_s7_signal_packed_dims_2.ircache";
  std::error_code ec;
  std::filesystem::remove(cache1, ec);
  std::filesystem::remove(cache2, ec);

  const std::string fp = sim::ComputeSha256Hex(kSv);
  auto saved1 = sim::SaveSimDesignCache(design, cache1, fp);
  ASSERT_TRUE(saved1.has_value()) << saved1.error().message;
  EXPECT_EQ(saved1->schema_version, sim::kIrCacheSchemaVersion);

  sim::IrCacheMetadata loaded_meta;
  auto loaded = sim::LoadSimDesignCache(cache1, fp, &loaded_meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  EXPECT_EQ(loaded_meta.schema_version, sim::kIrCacheSchemaVersion);
  EXPECT_EQ(loaded->signal_packed_dims, design.signal_packed_dims);
  check_dims(*loaded);

  auto saved2 = sim::SaveSimDesignCache(*loaded, cache2, fp);
  std::filesystem::remove(cache1, ec);
  std::filesystem::remove(cache2, ec);
  ASSERT_TRUE(saved2.has_value()) << saved2.error().message;
  EXPECT_EQ(saved2->content_sha256, saved1->content_sha256);
}

TEST(SignalPackedDimsIrTest, IrCacheRejectsCorruptSignalPackedDims) {
  const std::string kTiny = "module t; logic [3:0][7:0] x; endmodule\n";
  auto compiled = frontend::CompileStringWithDiagnostics("tiny_spd.sv", std::string(kTiny));
  ASSERT_FALSE(compiled.diagnostics.HasErrors());
  ASSERT_TRUE(compiled.design.has_value());
  ASSERT_EQ(compiled.design->signals.size(), 1u);
  ASSERT_EQ(compiled.design->signal_packed_dims.size(), 1u);

  const std::filesystem::path base_path =
      std::filesystem::temp_directory_path() / "svpp_s7_spd_corrupt_base.ircache";
  const std::filesystem::path test_path =
      std::filesystem::temp_directory_path() / "svpp_s7_spd_corrupt_test.ircache";
  std::error_code ec;
  std::filesystem::remove(base_path, ec);
  std::filesystem::remove(test_path, ec);

  const std::string fp = "s7_spd_fp";
  auto saved = sim::SaveSimDesignCache(*compiled.design, base_path, fp);
  ASSERT_TRUE(saved.has_value()) << saved.error().message;

  std::ifstream ifs(base_path, std::ios::binary);
  ASSERT_TRUE(ifs.is_open());
  std::vector<uint8_t> raw((std::istreambuf_iterator<char>(ifs)),
                           std::istreambuf_iterator<char>());
  ifs.close();
  std::filesystem::remove(base_path, ec);

  // Header: 8B magic + 4B schema + 8B payload_len + 32B digest + 4B fp_len + fp.size().
  const size_t payload_off = 8u + 4u + 8u + 32u + 4u + fp.size();
  ASSERT_GT(raw.size(), payload_off);
  const std::vector<uint8_t> base_payload(raw.begin() + static_cast<std::ptrdiff_t>(payload_off),
                                          raw.end());

  auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
    for (uint32_t i = 0; i < 4u; ++i) {
      b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  };
  auto push_u64 = [](std::vector<uint8_t>& b, uint64_t v) {
    for (uint32_t i = 0; i < 8u; ++i) {
      b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  };
  auto push_str = [&](std::vector<uint8_t>& b, std::string_view s) {
    push_u32(b, static_cast<uint32_t>(s.size()));
    b.insert(b.end(), s.begin(), s.end());
  };
  auto encode_words = [&](std::initializer_list<uint32_t> words) {
    std::vector<uint8_t> out;
    out.reserve(words.size() * 4u);
    for (uint32_t w : words) {
      push_u32(out, w);
    }
    return out;
  };
  auto write_v10 = [&](const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> digest_in;
    push_u32(digest_in, sim::kIrCacheSchemaVersion);
    push_u64(digest_in, sim::kIrCacheLayoutFingerprint);
    push_str(digest_in, fp);
    digest_in.insert(digest_in.end(), payload.begin(), payload.end());
    const std::string hex = sim::ComputeSha256Hex(digest_in);
    auto nib = [](char c) -> uint8_t {
      return (c >= '0' && c <= '9') ? static_cast<uint8_t>(c - '0')
                                    : static_cast<uint8_t>(10 + (c - 'a'));
    };
    std::array<uint8_t, 32> digest{};
    for (size_t i = 0; i < 32u; ++i) {
      digest[i] = static_cast<uint8_t>((nib(hex[i * 2u]) << 4u) | nib(hex[i * 2u + 1u]));
    }
    std::vector<uint8_t> bytes = {'S', 'V', 'I', 'R', 0x02, 0x00, 0x00, 0x00};
    push_u32(bytes, sim::kIrCacheSchemaVersion);
    push_u64(bytes, static_cast<uint64_t>(payload.size()));
    bytes.insert(bytes.end(), digest.begin(), digest.end());
    push_str(bytes, fp);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    std::ofstream ofs(test_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(ofs.good());
  };

  // Locate the serialized `signal_packed_dims` block: {nspd=1, sid=0, nd=2, 3, 0, 7, 0}.
  const std::vector<uint8_t> orig_spd = encode_words({1u, 0u, 2u, 3u, 0u, 7u, 0u});
  const auto it = std::search(base_payload.begin(), base_payload.end(), orig_spd.begin(),
                              orig_spd.end());
  ASSERT_NE(it, base_payload.end());
  const size_t spd_pos = static_cast<size_t>(it - base_payload.begin());
  EXPECT_EQ(std::search(it + 1, base_payload.end(), orig_spd.begin(), orig_spd.end()),
            base_payload.end());

  auto splice_payload = [&](const std::vector<uint8_t>& replacement) {
    std::vector<uint8_t> out;
    out.insert(out.end(), base_payload.begin(),
               base_payload.begin() + static_cast<std::ptrdiff_t>(spd_pos));
    out.insert(out.end(), replacement.begin(), replacement.end());
    out.insert(out.end(),
               base_payload.begin() + static_cast<std::ptrdiff_t>(spd_pos + orig_spd.size()),
               base_payload.end());
    return out;
  };

  // Baseline unmodified framing succeeds.
  write_v10(base_payload);
  EXPECT_TRUE(sim::LoadSimDesignCache(test_path, fp).has_value());

  // 1) nd == 1 (< 2) rejected with ErrorCode::kIo.
  write_v10(splice_payload(encode_words({1u, 0u, 1u, 3u, 0u})));
  {
    auto res = sim::LoadSimDesignCache(test_path, fp);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // 2) Duplicate sid_raw rejected with ErrorCode::kIo.
  write_v10(splice_payload(encode_words({2u, 0u, 2u, 3u, 0u, 7u, 0u, 0u, 2u, 3u, 0u, 7u, 0u})));
  {
    auto res = sim::LoadSimDesignCache(test_path, fp);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // 3) Out-of-range sid_raw rejected with ErrorCode::kIo.
  write_v10(splice_payload(encode_words({1u, 999u, 2u, 3u, 0u, 7u, 0u})));
  {
    auto res = sim::LoadSimDesignCache(test_path, fp);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  std::filesystem::remove(test_path, ec);
}

TEST(SignalPackedDimsIrTest, StaticTypedefQueueOf2dPackedAndCrossPkgClassStaticQueue) {
  const std::string kSv = R"(
package pk_q2d;
  localparam int M = 2;
  typedef logic [3:0][7:0] q_2d_t[$:M];
endpackage

// `$unit` class does NOT `import pk_q2d::*` and shadows `M`.
class holder_c;
  localparam int M = 99;
  static pk_q2d::q_2d_t sq;
endclass

module top;
  function automatic logic [31:0] push_and_peek(input logic [31:0] v);
    static pk_q2d::q_2d_t fn_q;
    logic [31:0] head;
    fn_q.push_back(v);
    head = fn_q[0];
    return {24'(fn_q.size()), head[7:0]};
  endfunction

  initial begin
    int k;
    logic [31:0] r;
    logic [31:0] head_sq;
    r = 32'h0;
    for (k = 0; k < 5; ++k) begin
      r = push_and_peek(32'hA0 + k);
      holder_c::sq.push_back(32'hB0 + k);
    end
    head_sq = holder_c::sq[0];
    $display("FNQ=%0d,%02h CLSQ=%0d,%02h",
             r[31:8], r[7:0], holder_c::sq.size(), head_sq[7:0]);
  end
endmodule
)";
  auto compiled = frontend::CompileStringWithDiagnostics("static_q2d.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());
  const ir::SimDesign& design = *compiled.design;

  auto find_sig_suffix = [&](std::string_view suffix) -> std::optional<SignalId> {
    for (const ir::SimSignal& s : design.signals) {
      if (s.full_path.ends_with(suffix)) {
        return s.id;
      }
    }
    return std::nullopt;
  };
  const auto fn_q_sid = find_sig_suffix(".fn_q");
  const auto cls_q_sid = find_sig_suffix("holder_c::sq");
  ASSERT_TRUE(fn_q_sid.has_value());
  ASSERT_TRUE(cls_q_sid.has_value());
  EXPECT_EQ(design.signal_packed_dims.find(fn_q_sid->raw), design.signal_packed_dims.end());
  EXPECT_EQ(design.signal_packed_dims.find(cls_q_sid->raw), design.signal_packed_dims.end());

  sim::Kernel kernel(design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("FNQ=3,a0 CLSQ=3,b0"), std::string::npos) << res->stdout_text;
}

}  // namespace
