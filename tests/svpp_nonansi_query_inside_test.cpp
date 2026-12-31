/**
 * @file svpp_nonansi_query_inside_test.cpp
 * @brief End-to-end positive, negative, and compile-time-vs-runtime parity tests for IEEE 1800-2023
 * non-ANSI body declarations, §20.7 array query functions, packed slice bounds, and
 * §11.4.13/§12.5.4 `inside` / `case (...) inside` semantics.
 */
#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using namespace svpp;

std::string RunAndCaptureStdout(std::string_view sv_source) {
  auto compiled =
      frontend::CompileStringWithDiagnostics("nonansi_query_inside.sv", std::string(sv_source));
  EXPECT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  if (compiled.diagnostics.HasErrors() || !compiled.design.has_value()) {
    return {};
  }
  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().message);
  return res.has_value() ? res->stdout_text : std::string{};
}

// =============================================================================
// 1. Non-ANSI body declarations, declaration order, and ANSI scoping rules
// =============================================================================

TEST(NonAnsiQueryInsideTest, NonAnsiBodyTypedefLocalparamAndDeclOrder) {
  const std::string out = RunAndCaptureStdout(R"(
module wide_pipe #(parameter int W = 4) (din, din_echo, dout, w_in, s_in, w_out);
  typedef logic [W-1:0] word_t;
  localparam int DW = W * 2;
  input  word_t din;
  output logic [$bits(din)-1:0] din_echo;
  output logic [DW-1:0] dout;
  output int w_in, s_in, w_out;
  localparam int S_IN = $size(din);
  assign din_echo = din;
  assign dout = {~din, din};
  assign w_in = $bits(din);
  assign s_in = S_IN;
  assign w_out = $bits(dout);
endmodule
module top;
  logic [7:0] in8 = 8'hA5, echo8, out8;
  logic [15:0] out16;
  logic [3:0] in4 = 4'hC, echo4;
  int wi8, si8, wo8, wi4, si4, wo4;
  wide_pipe #(.W(8)) u_w8(.din(in8), .din_echo(echo8), .dout(out16),
                          .w_in(wi8), .s_in(si8), .w_out(wo8));
  wide_pipe          u_w4(.din(in4), .din_echo(echo4), .dout(out8),
                          .w_in(wi4), .s_in(si4), .w_out(wo4));
  initial #1 $display("%0d,%0d,%0d,%h,%h|%0d,%0d,%0d,%h,%h",
                      wi8, si8, wo8, echo8, out16, wi4, si4, wo4, echo4, out8);
endmodule
)");
  EXPECT_EQ(out, "8,8,16,a5,5aa5|4,4,8,c,3c\n");
}

TEST(NonAnsiQueryInsideTest, NonAnsiRejectsBodyParamOverrideWhenParamHeaderPresent) {
  auto with_param_hdr = frontend::CompileStringWithDiagnostics("bad_body_override1.sv", R"(
module child #(parameter int W = 4) (a);
  parameter int BODY_P = 1;
  input logic [W-1:0] a;
endmodule
module top;
  logic [3:0] a = 4'h5;
  child #(.BODY_P(99)) u0(.a(a));
endmodule
)");
  EXPECT_TRUE(with_param_hdr.diagnostics.HasErrors());

  auto with_empty_hdr = frontend::CompileStringWithDiagnostics("bad_body_override2.sv", R"(
module child #() (a);
  parameter int BODY_P = 1;
  input logic [BODY_P-1:0] a;
endmodule
module top;
  logic a = 1'b1;
  child #(.BODY_P(99)) u0(.a(a));
endmodule
)");
  EXPECT_TRUE(with_empty_hdr.diagnostics.HasErrors());
}

TEST(NonAnsiQueryInsideTest, AnsiModuleWithoutParamHeaderNotShadowedByBodyDecls) {
  const std::string out = RunAndCaptureStdout(R"(
localparam int W = 8;
typedef logic [7:0] bus_t;

module ansi_mod(input bus_t a, input logic [W-1:0] b,
                output int wa, output int wb, output int bw, output int bs);
  localparam int W = 4;
  typedef logic [3:0] bus_t;
  bus_t local_sig;
  assign wa = $bits(a);
  assign wb = $bits(b);
  assign bw = W;
  assign bs = $bits(local_sig);
endmodule

module top;
  logic [7:0] a = 8'h12, b = 8'h34;
  int wa, wb, bw, bs;
  ansi_mod u0(.a(a), .b(b), .wa(wa), .wb(wb), .bw(bw), .bs(bs));
  initial #1 $display("%0d,%0d,%0d,%0d", wa, wb, bw, bs);
endmodule
)");
  EXPECT_EQ(out, "8,8,4,4\n");
}

// =============================================================================
// 2. IEEE 1800-2023 §20.7 array queries: compile-time vs runtime bit-exact parity
// =============================================================================

TEST(NonAnsiQueryInsideTest, ArrayQueryParityAllEightQueriesPackedTypesAndAtoms) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  localparam logic [15:8] TAG_F = 8'hA5;
  localparam logic [0:7]  ASC_F = 8'h5A;
  localparam logic [3:-4] NEG_F = 8'h3C;
  localparam logic [0:0]  ONE_F = 1'b1;
  logic scal_v;

  // Compile-time queries on all 4 vector shapes + int/byte atoms
  localparam int CT_LO = $low(TAG_F), CT_HI = $high(TAG_F), CT_L = $left(TAG_F),
                 CT_R = $right(TAG_F), CT_SZ = $size(TAG_F), CT_INC = $increment(TAG_F),
                 CT_D = $dimensions(TAG_F), CT_UD = $unpacked_dimensions(TAG_F);
  localparam int CA_LO = $low(ASC_F), CA_HI = $high(ASC_F), CA_L = $left(ASC_F),
                 CA_R = $right(ASC_F), CA_SZ = $size(ASC_F), CA_INC = $increment(ASC_F),
                 CA_D = $dimensions(ASC_F), CA_UD = $unpacked_dimensions(ASC_F);
  localparam int CN_LO = $low(NEG_F), CN_HI = $high(NEG_F), CN_L = $left(NEG_F),
                 CN_R = $right(NEG_F), CN_SZ = $size(NEG_F), CN_INC = $increment(NEG_F),
                 CN_D = $dimensions(NEG_F), CN_UD = $unpacked_dimensions(NEG_F);
  localparam int C1_LO = $low(ONE_F), C1_HI = $high(ONE_F), C1_L = $left(ONE_F),
                 C1_R = $right(ONE_F), C1_SZ = $size(ONE_F), C1_INC = $increment(ONE_F),
                 C1_D = $dimensions(ONE_F), C1_UD = $unpacked_dimensions(ONE_F);
  localparam int CS_D = $dimensions(scal_v), CS_UD = $unpacked_dimensions(scal_v);
  localparam integer CS_SZ = $size(scal_v);
  localparam int CI_SZ = $size(int), CI_HI = $high(int), CI_LO = $low(int),
                 CI_L = $left(int), CI_R = $right(int), CI_INC = $increment(int),
                 CI_D = $dimensions(int), CI_UD = $unpacked_dimensions(int);
  localparam int CB_SZ = $size(byte), CB_HI = $high(byte), CB_LO = $low(byte),
                 CB_INC = $increment(byte), CB_D = $dimensions(byte);

  int rt_lo, rt_hi, rt_l, rt_r, rt_sz, rt_inc, rt_d, rt_ud;
  int ra_lo, ra_hi, ra_l, ra_r, ra_sz, ra_inc, ra_d, ra_ud;
  int rn_lo, rn_hi, rn_l, rn_r, rn_sz, rn_inc, rn_d, rn_ud;
  int r1_lo, r1_hi, r1_l, r1_r, r1_sz, r1_inc, r1_d, r1_ud;
  int rs_d, rs_ud, ri_sz, ri_hi, ri_lo, ri_l, ri_r, ri_inc, ri_d, ri_ud;
  int rb_sz, rb_hi, rb_lo, rb_inc, rb_d;
  integer rs_sz;

  assign rt_lo = $low(TAG_F);  assign rt_hi = $high(TAG_F);  assign rt_l = $left(TAG_F);
  assign rt_r  = $right(TAG_F); assign rt_sz = $size(TAG_F); assign rt_inc = $increment(TAG_F);
  assign rt_d  = $dimensions(TAG_F); assign rt_ud = $unpacked_dimensions(TAG_F);

  assign ra_lo = $low(ASC_F);  assign ra_hi = $high(ASC_F);  assign ra_l = $left(ASC_F);
  assign ra_r  = $right(ASC_F); assign ra_sz = $size(ASC_F); assign ra_inc = $increment(ASC_F);
  assign ra_d  = $dimensions(ASC_F); assign ra_ud = $unpacked_dimensions(ASC_F);

  assign rn_lo = $low(NEG_F);  assign rn_hi = $high(NEG_F);  assign rn_l = $left(NEG_F);
  assign rn_r  = $right(NEG_F); assign rn_sz = $size(NEG_F); assign rn_inc = $increment(NEG_F);
  assign rn_d  = $dimensions(NEG_F); assign rn_ud = $unpacked_dimensions(NEG_F);

  assign r1_lo = $low(ONE_F);  assign r1_hi = $high(ONE_F);  assign r1_l = $left(ONE_F);
  assign r1_r  = $right(ONE_F); assign r1_sz = $size(ONE_F); assign r1_inc = $increment(ONE_F);
  assign r1_d  = $dimensions(ONE_F); assign r1_ud = $unpacked_dimensions(ONE_F);

  assign rs_d  = $dimensions(scal_v); assign rs_ud = $unpacked_dimensions(scal_v);
  assign rs_sz = $size(scal_v);
  assign ri_sz = $size(int); assign ri_hi = $high(int); assign ri_lo = $low(int);
  assign ri_l  = $left(int); assign ri_r = $right(int); assign ri_inc = $increment(int);
  assign ri_d  = $dimensions(int); assign ri_ud = $unpacked_dimensions(int);
  assign rb_sz = $size(byte); assign rb_hi = $high(byte); assign rb_lo = $low(byte);
  assign rb_inc = $increment(byte); assign rb_d = $dimensions(byte);

  initial #1 begin
    $display("CT:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d|CA:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d",
             CT_LO, CT_HI, CT_L, CT_R, CT_SZ, CT_INC, CT_D, CT_UD,
             CA_LO, CA_HI, CA_L, CA_R, CA_SZ, CA_INC, CA_D, CA_UD);
    $display("RT:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d|RA:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d",
             rt_lo, rt_hi, rt_l, rt_r, rt_sz, rt_inc, rt_d, rt_ud,
             ra_lo, ra_hi, ra_l, ra_r, ra_sz, ra_inc, ra_d, ra_ud);
    $display("CN:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d|C1:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d",
             CN_LO, CN_HI, CN_L, CN_R, CN_SZ, CN_INC, CN_D, CN_UD,
             C1_LO, C1_HI, C1_L, C1_R, C1_SZ, C1_INC, C1_D, C1_UD);
    $display("RN:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d|R1:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d",
             rn_lo, rn_hi, rn_l, rn_r, rn_sz, rn_inc, rn_d, rn_ud,
             r1_lo, r1_hi, r1_l, r1_r, r1_sz, r1_inc, r1_d, r1_ud);
    $display("CS:%0d,%0d,%0d|CI:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d|CB:%0d,%0d,%0d,%0d,%0d",
             CS_D, CS_UD, $isunknown(CS_SZ),
             CI_SZ, CI_HI, CI_LO, CI_L, CI_R, CI_INC, CI_D, CI_UD,
             CB_SZ, CB_HI, CB_LO, CB_INC, CB_D);
    $display("RS:%0d,%0d,%0d|RI:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d|RB:%0d,%0d,%0d,%0d,%0d",
             rs_d, rs_ud, $isunknown(rs_sz),
             ri_sz, ri_hi, ri_lo, ri_l, ri_r, ri_inc, ri_d, ri_ud,
             rb_sz, rb_hi, rb_lo, rb_inc, rb_d);
  end
endmodule
)");
  EXPECT_EQ(out,
            "CT:8,15,15,8,8,1,1,0|CA:0,7,0,7,8,-1,1,0\n"
            "RT:8,15,15,8,8,1,1,0|RA:0,7,0,7,8,-1,1,0\n"
            "CN:-4,3,3,-4,8,1,1,0|C1:0,0,0,0,1,1,1,0\n"
            "RN:-4,3,3,-4,8,1,1,0|R1:0,0,0,0,1,1,1,0\n"
            "CS:0,0,1|CI:32,31,0,31,0,1,1,0|CB:8,7,0,1,1\n"
            "RS:0,0,1|RI:32,31,0,31,0,1,1,0|RB:8,7,0,1,1\n");
}

TEST(NonAnsiQueryInsideTest, ArrayQueryParityMultiDimStructsClassesStringsAndUnpackedTypedefs) {
  const std::string out = RunAndCaptureStdout(R"(
class aq_handle_c;
  int v;
endclass

module top;
  typedef logic [7:4] nib_t;
  typedef struct packed { logic [3:0] a; logic [3:0] b; } p8_t;
  typedef struct packed { logic b; } bit1_t;
  typedef struct { int a; logic [7:0] b; } us_t;
  typedef logic [7:0] mem_t [0:3];

  logic [3:0][7:4] mat2d;
  nib_t [3:0]      nvec;
  int [2:0]        ip_arr;
  p8_t [2:0]       sp_arr;
  bit1_t           b1_v;
  bit1_t [3:0]     b1_arr;
  us_t             us_v;
  aq_handle_c      cls_h;
  string           str_v = "hello";

  // Compile-time queries
  localparam int C_M2D = $dimensions(mat2d), C_M2U = $unpacked_dimensions(mat2d),
                 C_M2_S1 = $size(mat2d, 1), C_M2_H2 = $high(mat2d, 2), C_M2_L2 = $low(mat2d, 2);
  localparam int C_NV_D = $dimensions(nvec), C_NV_S1 = $size(nvec, 1),
                 C_NV_H2 = $high(nvec, 2), C_NV_L2 = $low(nvec, 2);
  localparam int C_IP_D = $dimensions(ip_arr), C_IP_S1 = $size(ip_arr, 1),
                 C_IP_S2 = $size(ip_arr, 2), C_IP_H2 = $high(ip_arr, 2);
  localparam int C_SP_D = $dimensions(sp_arr), C_SP_S1 = $size(sp_arr, 1),
                 C_SP_S2 = $size(sp_arr, 2), C_SP_H2 = $high(sp_arr, 2);
  localparam int C_B1_D = $dimensions(b1_v), C_B1_SZ = $size(b1_v),
                 C_B1A_D = $dimensions(b1_arr), C_B1A_S1 = $size(b1_arr, 1),
                 C_B1A_S2 = $size(b1_arr, 2);
  localparam int C_US_D = $dimensions(us_v), C_UST_D = $dimensions(us_t),
                 C_CL_D = $dimensions(cls_h), C_STR_D = $dimensions(str_v),
                 C_STR_U = $unpacked_dimensions(str_v), C_STRT_D = $dimensions(string);
  localparam int C_MEM_D = $dimensions(mem_t), C_MEM_U = $unpacked_dimensions(mem_t),
                 C_MEM_S1 = $size(mem_t, 1), C_MEM_S2 = $size(mem_t, 2),
                 C_MEM_I1 = $increment(mem_t, 1), C_MEM_I2 = $increment(mem_t, 2);

  initial begin
    $display("C1:%0d,%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d",
             C_M2D, C_M2U, C_M2_S1, C_M2_H2, C_M2_L2,
             C_NV_D, C_NV_S1, C_NV_H2, C_NV_L2,
             C_IP_D, C_IP_S1, C_IP_S2, C_IP_H2,
             C_SP_D, C_SP_S1, C_SP_S2, C_SP_H2);
    $display("R1:%0d,%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d",
             $dimensions(mat2d), $unpacked_dimensions(mat2d), $size(mat2d, 1),
             $high(mat2d, 2), $low(mat2d, 2),
             $dimensions(nvec), $size(nvec, 1), $high(nvec, 2), $low(nvec, 2),
             $dimensions(ip_arr), $size(ip_arr, 1), $size(ip_arr, 2), $high(ip_arr, 2),
             $dimensions(sp_arr), $size(sp_arr, 1), $size(sp_arr, 2), $high(sp_arr, 2));
    $display("C2:%0d,%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d,%0d,%0d",
             C_B1_D, C_B1_SZ, C_B1A_D, C_B1A_S1, C_B1A_S2,
             C_US_D, C_UST_D, C_CL_D, C_STR_D, C_STR_U, C_STRT_D,
             C_MEM_D, C_MEM_U, C_MEM_S1, C_MEM_S2, C_MEM_I1, C_MEM_I2);
    $display("R2:%0d,%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d,%0d,%0d|%0d",
             $dimensions(b1_v), $size(b1_v), $dimensions(b1_arr),
             $size(b1_arr, 1), $size(b1_arr, 2),
             $dimensions(us_v), $dimensions(us_t), $dimensions(cls_h),
             $dimensions(str_v), $unpacked_dimensions(str_v), $dimensions(string),
             $dimensions(mem_t), $unpacked_dimensions(mem_t),
             $size(mem_t, 1), $size(mem_t, 2), $increment(mem_t, 1), $increment(mem_t, 2),
             $size(str_v));
  end
endmodule
)");
  EXPECT_EQ(out,
            "C1:2,0,4,7,4|2,4,7,4|2,3,32,31|2,3,8,7\n"
            "R1:2,0,4,7,4|2,4,7,4|2,3,32,31|2,3,8,7\n"
            "C2:1,1,2,4,1|0,0,0,1,0,1|2,1,4,8,-1,1\n"
            "R2:1,1,2,4,1|0,0,0,1,0,1|2,1,4,8,-1,1|5\n");
}

TEST(NonAnsiQueryInsideTest, ArrayQueryPackagesReexportGenLocalMembersIndexAndDirectSlices) {
  const std::string out = RunAndCaptureStdout(R"(
package aq_p1;
  typedef struct packed { logic [15:8] tag; logic [0:7] asc; } pkt_t;
  localparam int          P_INT = 42;
  localparam logic [15:8] P_TAG = 8'hA5;
  localparam pkt_t        PKT   = 16'hA55A;
  logic [15:8]            pkg_v = 8'h3C;
endpackage

package aq_p2;
  import aq_p1::*;
  export aq_p1::*;
endpackage

module top;
  import aq_p1::*;

  localparam logic [15:8] TAG_F = 8'hA5;
  localparam logic [0:7]  ASC_F = 8'h5A;
  localparam logic [15:8] MIX_P [2:5] = '{8'h11, 8'h22, 8'h33, 8'h44};

  logic [15:8] mix_arr [2:5];
  pkt_t        pkt;
  logic [15:0] data = 16'hBEEF;

  // Compile-time checks: package int, re-export, package struct member, indexed param
  localparam int C_PI_H = $high(aq_p1::P_INT), C_PI_S = $size(aq_p1::P_INT);
  localparam int C_RE_H = $high(aq_p2::P_TAG), C_RE_L = $low(aq_p2::P_TAG);
  localparam int C_PK_H = $high(aq_p1::PKT.tag), C_PK_L = $low(aq_p1::PKT.tag),
                 C_PK_I = $increment(aq_p1::PKT.asc);
  localparam int C_IX_D = $dimensions(MIX_P[2]), C_IX_U = $unpacked_dimensions(MIX_P[2]),
                 C_IX_H = $high(MIX_P[2]), C_IX_L = $low(MIX_P[2]), C_IX_S = $size(MIX_P[2]);

  // Generate-local typed localparam query + direct slice
  int g_ch, g_cl, g_rh, g_rl;
  logic [7:0] g_sl;
  generate
    if (1) begin : g_blk
      localparam logic [15:8] G_TAG = 8'h96;
      localparam int G_HI = $high(G_TAG), G_LO = $low(G_TAG);
      assign g_ch = G_HI;
      assign g_cl = G_LO;
      assign g_rh = $high(G_TAG);
      assign g_rl = $low(G_TAG);
      assign g_sl = G_TAG[$high(G_TAG):$low(G_TAG)];
    end
  endgenerate

  // Direct packed slices using §20.7 bounds on params, struct members, array elems, and signals
  logic [7:0] sl_tag_self, sl_asc_self, sl_pkt_tag, sl_pkt_asc, sl_arr_elem, sl_data_rng,
              sl_data_idx;
  logic [3:0] sl_asc_nib;
  logic       sl_data_bit;

  assign sl_tag_self = TAG_F[$high(TAG_F):$low(TAG_F)];
  assign sl_asc_self = ASC_F[$left(ASC_F):$right(ASC_F)];
  assign sl_asc_nib  = ASC_F[0:3];
  assign sl_pkt_tag  = pkt.tag[$high(pkt.tag):$low(pkt.tag)];
  assign sl_pkt_asc  = pkt.asc[$left(pkt.asc):$right(pkt.asc)];
  assign sl_arr_elem = mix_arr[2][$high(mix_arr, 2):$low(mix_arr, 2)];
  assign sl_data_rng = data[$high(TAG_F):$low(TAG_F)];
  assign sl_data_idx = data[$low(TAG_F) +: $size(TAG_F)];
  assign sl_data_bit = data[$high(TAG_F)];

  initial begin
    pkt.tag = 8'hC3;
    pkt.asc = 8'h3C;
    mix_arr[2] = 8'h7E;
    #1;
    $display("CP:%0d,%0d|%0d,%0d|%0d,%0d,%0d|%0d,%0d,%0d,%0d,%0d",
             C_PI_H, C_PI_S, C_RE_H, C_RE_L, C_PK_H, C_PK_L, C_PK_I,
             C_IX_D, C_IX_U, C_IX_H, C_IX_L, C_IX_S);
    $display("RP:%0d,%0d|%0d,%0d|%0d,%0d,%0d|%0d,%0d,%0d,%0d,%0d|%0d,%0d,%0d",
             $high(aq_p1::P_INT), $size(aq_p1::P_INT),
             $high(aq_p2::P_TAG), $low(aq_p2::P_TAG),
             $high(aq_p1::PKT.tag), $low(aq_p1::PKT.tag), $increment(aq_p1::PKT.asc),
             $dimensions(MIX_P[2]), $unpacked_dimensions(MIX_P[2]),
             $high(MIX_P[2]), $low(MIX_P[2]), $size(MIX_P[2]),
             $high(pkg_v), $low(pkg_v), $size(pkg_v));
    $display("G:%0d,%0d,%0d,%0d,%h|S:%h,%h,%h,%h,%h,%h,%h,%h,%b",
             g_ch, g_cl, g_rh, g_rl, g_sl,
             sl_tag_self, sl_asc_self, sl_asc_nib, sl_pkt_tag, sl_pkt_asc,
             sl_arr_elem, sl_data_rng, sl_data_idx, sl_data_bit);
  end
endmodule
)");
  EXPECT_EQ(out,
            "CP:31,32|15,8|15,8,-1|1,0,15,8,8\n"
            "RP:31,32|15,8|15,8,-1|1,0,15,8,8|15,8,8\n"
            "G:15,8,15,8,96|S:a5,5a,5,c3,3c,7e,be,be,1\n");
}

TEST(NonAnsiQueryInsideTest, ArrayQueryRuntimeDimAssocOutOfRangeAndUnknownError) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  logic [3:0][7:4] mat;
  int aa[string];

  localparam integer C_OOB0 = $size(mat, 0);
  localparam integer C_OOB3 = $size(mat, 3);

  integer r_sz [0:3];
  integer r_hi [0:3];
  integer r_aa_l, r_aa_r, r_aa_lo, r_aa_hi, r_aa_inc;
  int r_aa_sz, r_aa_d2s, r_aa_d2h;

  initial begin
    for (int d = 0; d <= 3; d++) begin
      r_sz[d] = $size(mat, d);
      r_hi[d] = $high(mat, d);
    end
    aa["k1"] = 10;
    aa["k2"] = 20;
    aa["k3"] = 30;
    r_aa_sz  = $size(aa);
    r_aa_l   = $left(aa);
    r_aa_r   = $right(aa);
    r_aa_lo  = $low(aa);
    r_aa_hi  = $high(aa);
    r_aa_inc = $increment(aa);
    r_aa_d2s = $size(aa, 2);
    r_aa_d2h = $high(aa, 2);
    $display("OOB:%0d,%0d,%0d,%0d|LOOP:%0d,%0d,%0d,%0d,%0d,%0d|AA:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d",
             $isunknown(C_OOB0), $isunknown(C_OOB3),
             $isunknown($size(mat, 0)), $isunknown($size(mat, 3)),
             $isunknown(r_sz[0]), r_sz[1], r_sz[2], $isunknown(r_sz[3]),
             r_hi[1], r_hi[2],
             r_aa_sz, $isunknown(r_aa_l), $isunknown(r_aa_r), $isunknown(r_aa_lo),
             $isunknown(r_aa_hi), $isunknown(r_aa_inc), r_aa_d2s, r_aa_d2h);
  end
endmodule
)");
  EXPECT_EQ(out, "OOB:1,1,1,1|LOOP:1,4,4,1,3,7|AA:3,1,1,1,1,1,32,31\n");

  // Unknown identifier in compile-time and runtime array queries must fail cleanly.
  auto bad_const = frontend::CompileStringWithDiagnostics("bad_aq_const.sv", R"(
module top;
  localparam int X = $size(no_such_ident);
endmodule
)");
  EXPECT_TRUE(bad_const.diagnostics.HasErrors());

  auto bad_rt = frontend::CompileStringWithDiagnostics("bad_aq_rt.sv", R"(
module top;
  int x;
  initial x = $size(no_such_ident);
endmodule
)");
  EXPECT_TRUE(bad_rt.diagnostics.HasErrors());
}

// =============================================================================
// 3. `inside` and `case (...) inside` in constant functions, generate & runtime
// =============================================================================

TEST(NonAnsiQueryInsideTest, InsideAndCaseInsideConstFuncEdgeCasesAndRuntime) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  localparam int ARR [0:2] = '{10, 20, 30};
  localparam logic [7:0] A = 8'd12, B = 8'd8;
  localparam logic [95:0] W96 = 96'h1234_5678_9ABC_DEF0_1122_3344;

  // Core + edge-case constant `inside` expressions
  localparam bit IN_D    = (8'd4 inside {8'd1, 8'd4, 8'd7});
  localparam bit IN_R    = (8'd12 inside {[8'd10:8'd15]});
  localparam bit IN_HI   = (8'd200 inside {[8'd100:$]});
  localparam bit IN_LO   = (8'd3 inside {[$:8'd5]});
  localparam bit IN_W1   = (4'b1010 inside {4'b10??});
  localparam bit IN_W0   = (4'b0110 inside {4'b10??});
  localparam bit IN_A1   = (20 inside {ARR});
  localparam bit IN_A0   = (25 inside {ARR});
  localparam bit IN_F1   = (8'hFF inside {'1});
  localparam bit IN_F0   = (8'hFE inside {'1});
  localparam bit IN_FX   = (4'b1010 inside {'x});
  localparam bit IN_ADD  = ((A + B) inside {8'd20});
  localparam logic IN_UX = (8'hxx inside {[$:$]});
  localparam bit IN_UOK  = (8'd42 inside {[$:$]});
  localparam bit IN_NEG1 = (-95 inside {[-100 +:% 10]});
  localparam bit IN_NEG0 = (-115 inside {[-100 +:% 10]});
  localparam bit IN_W96R =
      (W96 inside {[96'h1234_5678_9ABC_DEF0_1122_3300:96'h1234_5678_9ABC_DEF0_1122_33FF]});
  localparam bit IN_W96W = (W96 inside {96'h1234_5678_9ABC_DEF0_1122_????});
  localparam bit IN_W96N = (W96 inside {96'h1234_5678_9ABC_DEF0_1122_0000});

  function automatic int classify_tol(input logic [7:0] x);
    case (x) inside
      8'd1, 8'd3:       classify_tol = 1;
      [8'd10 +:- 8'd2]: classify_tol = 2;
      8'b1010_????:     classify_tol = 3;
      default:          classify_tol = 0;
    endcase
  endfunction

  // Common unsigned width check: unsigned 4'hF zero-extends to 32'h0000_000F, NOT -1
  function automatic int check_case_width(input logic [3:0] x);
    case (x) inside
      -1:      check_case_width = 9;
      8'h0F:   check_case_width = 5;
      default: check_case_width = 0;
    endcase
  endfunction

  localparam int CF1 = classify_tol(8'd3), CF2L = classify_tol(8'd8),
                 CF2H = classify_tol(8'd12), CF2O = classify_tol(8'd13),
                 CF3 = classify_tol(8'hA9), CF_CW = check_case_width(4'hF);

  logic gen_ok;
  generate
    if (CF3 == 3 && CF2L == 2 && CF2H == 2 && CF2O == 0 && CF_CW == 5 &&
        IN_A1 && !IN_A0 && IN_F1 && !IN_F0 && IN_FX && IN_ADD &&
        IN_NEG1 && !IN_NEG0 && IN_W96R && IN_W96W && !IN_W96N) begin : g_ok
      assign gen_ok = 1'b1;
    end else begin : g_bad
      assign gen_ok = 1'b0;
    end
  endgenerate

  logic [7:0] rx = 8'd12;
  logic [3:0] rw = 4'b1001;
  logic [7:0] ra = 8'd12, rb = 8'd8;

  initial #1 begin
    $display("C:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d|%0d,%0d,%0d,%0d,%0d,%0d|%0d,%0d|%0d,%0d,%0d",
             IN_D, IN_R, IN_HI, IN_LO, IN_W1, IN_W0, IN_A1, IN_A0,
             IN_F1, IN_F0, IN_FX, IN_ADD, $isunknown(IN_UX), IN_UOK,
             IN_NEG1, IN_NEG0, IN_W96R, IN_W96W, IN_W96N);
    $display("F:%0d,%0d,%0d,%0d,%0d,%0d,%0d|R:%0d,%0d,%0d,%0d,%0d,%0d",
             CF1, CF2L, CF2H, CF2O, CF3, CF_CW, gen_ok,
             (rx inside {8'd1, [8'd10:8'd15]}), (rw inside {4'b10??}),
             ((ra + rb) inside {8'd20}), classify_tol(rx),
             classify_tol(8'hAF), check_case_width(4'hF));
  end
endmodule
)");
  EXPECT_EQ(out,
            "C:1,1,1,1,1,0,1,0|1,0,1,1,1,1|1,0|1,1,0\n"
            "F:1,2,2,0,3,5,1|R:1,1,1,2,3,5\n");
}

TEST(NonAnsiQueryInsideTest, ToleranceRangeExactArithmeticParityAndSingleEval) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  // Compile-time tolerance ranges: unsigned wrap, signed overflow, negative pct, wide pct, real.
  localparam bit C_U0     = (8'd2 inside {[8'd2 +:- 8'd5]});
  localparam bit C_U0_OUT = (8'd255 inside {[8'd2 +:- 8'd5]});
  localparam bit C_U1     = (8'd250 inside {[8'd250 +:- 8'd10]});
  localparam bit C_U1_OUT = (8'd0 inside {[8'd250 +:- 8'd10]});
  localparam bit C_S0     = ((-8'sd125) inside {[-8'sd125 +:- 8'sd10]});
  localparam bit C_P1     = (-95 inside {[-100 +:% 10]});
  localparam bit C_P0     = (-115 inside {[-100 +:% 10]});
  localparam bit C_PN     = (10 inside {[10 +:% -5]});
  localparam bit C_BG     = (100_000_000 inside {[100_000_000 +:% 50]});
  localparam bit C_RL1    = (10.5 inside {[10.0 +:- 0.6]});
  localparam bit C_RL0    = (10.5 inside {[10.0 +:% 4.0]});
  localparam bit C_RL2    = (10.5 inside {[10.0 +:% 6.0]});

  logic [7:0]        u_lo = 8'd2, u_hi = 8'd250, u_wrap = 8'd255, u_zero = 8'd0;
  logic signed [7:0] s_lo = -8'sd125;
  int                i_in = -95, i_out = -115, i_ten = 10, i_big = 100_000_000;
  real               r_v  = 10.5;

  // Pure RTL always_comb path (kernel_pure_eval + kernel_pure_stmt).
  logic comb_u0, comb_u0_out, comb_u1, comb_u1_out, comb_s0, comb_p1, comb_p0, comb_pn, comb_bg;
  int   comb_case_s, comb_case_u;
  always_comb begin
    comb_u0     = (u_lo inside {[8'd2 +:- 8'd5]});
    comb_u0_out = (u_wrap inside {[8'd2 +:- 8'd5]});
    comb_u1     = (u_hi inside {[8'd250 +:- 8'd10]});
    comb_u1_out = (u_zero inside {[8'd250 +:- 8'd10]});
    comb_s0     = (s_lo inside {[-8'sd125 +:- 8'sd10]});
    comb_p1     = (i_in inside {[-100 +:% 10]});
    comb_p0     = (i_out inside {[-100 +:% 10]});
    comb_pn     = (i_ten inside {[10 +:% -5]});
    comb_bg     = (i_big inside {[100_000_000 +:% 50]});
    case (s_lo) inside
      [-8'sd125 +:- 8'sd10]: comb_case_s = 1;
      default:               comb_case_s = 0;
    endcase
    case (u_lo) inside
      [8'd2 +:- 8'd5]: comb_case_u = 1;
      default:         comb_case_u = 0;
    endcase
  end

  // Single-evaluation side-effect counters for both `+:-` and `+:%`.
  int c_val = 0, c_tol = 0, c_pval = 0, c_ppct = 0;
  function automatic int bump_val();
    c_val = c_val + 1;
    return 20;
  endfunction
  function automatic int bump_tol();
    c_tol = c_tol + 1;
    return 5;
  endfunction
  function automatic int bump_pval();
    c_pval = c_pval + 1;
    return 100;
  endfunction
  function automatic int bump_ppct();
    c_ppct = c_ppct + 1;
    return 10;
  endfunction

  bit rt_u0, rt_u0_out, rt_u1, rt_u1_out, rt_s0, rt_p1, rt_p0, rt_pn, rt_bg;
  bit rt_rl1, rt_rl0, rt_rl2, se_pm, se_pct;

  initial #1 begin
    rt_u0     = (u_lo inside {[8'd2 +:- 8'd5]});
    rt_u0_out = (u_wrap inside {[8'd2 +:- 8'd5]});
    rt_u1     = (u_hi inside {[8'd250 +:- 8'd10]});
    rt_u1_out = (u_zero inside {[8'd250 +:- 8'd10]});
    rt_s0     = (s_lo inside {[-8'sd125 +:- 8'sd10]});
    rt_p1     = (i_in inside {[-100 +:% 10]});
    rt_p0     = (i_out inside {[-100 +:% 10]});
    rt_pn     = (i_ten inside {[10 +:% -5]});
    rt_bg     = (i_big inside {[100_000_000 +:% 50]});
    rt_rl1    = (r_v inside {[10.0 +:- 0.6]});
    rt_rl0    = (r_v inside {[10.0 +:% 4.0]});
    rt_rl2    = (r_v inside {[10.0 +:% 6.0]});
    se_pm     = (22 inside {[bump_val() +:- bump_tol()]});
    se_pct    = (108 inside {[bump_pval() +:% bump_ppct()]});
    $display("CT:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d|%0d,%0d,%0d",
             C_U0, C_U0_OUT, C_U1, C_U1_OUT, C_S0, C_P1, C_P0, C_PN, C_BG,
             C_RL1, C_RL0, C_RL2);
    $display("RT:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d|%0d,%0d,%0d",
             rt_u0, rt_u0_out, rt_u1, rt_u1_out, rt_s0, rt_p1, rt_p0, rt_pn, rt_bg,
             rt_rl1, rt_rl0, rt_rl2);
    $display("CB:%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d|%0d,%0d|SE:%0d,%0d,%0d,%0d,%0d,%0d",
             comb_u0, comb_u0_out, comb_u1, comb_u1_out, comb_s0, comb_p1, comb_p0,
             comb_pn, comb_bg, comb_case_s, comb_case_u,
             se_pm, c_val, c_tol, se_pct, c_pval, c_ppct);
  end
endmodule
)");
  EXPECT_EQ(out,
            "CT:1,0,1,0,1,1,0,0,1|1,0,1\n"
            "RT:1,0,1,0,1,1,0,0,1|1,0,1\n"
            "CB:1,0,1,0,1,1,0,0,1|1,1|SE:1,1,1,1,1,1\n");
}

TEST(NonAnsiQueryInsideTest, ShadowedFunctionArgQuerySliceAndIndexedPartSelect) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  logic [3:0] x = 4'hA;

  function automatic logic [7:0] slice_const_bounds(input logic [15:8] x);
    return x[$high(x):$low(x)];
  endfunction

  function automatic logic [7:0] slice_indexed_bounds(input logic [15:8] x);
    return x[$low(x) +: $size(x)];
  endfunction

  function automatic int query_sliced_arg(input logic [15:8] x);
    return $size(x[$high(x):$low(x)]) * 100 + $size(x[$low(x) +: $size(x)]);
  endfunction

  function automatic logic [15:0] lhs_const_slice(input logic [15:8] x);
    logic [15:0] y = 16'h0000;
    y[$high(x):$low(x)] = x;
    return y;
  endfunction

  function automatic logic [15:0] lhs_indexed_slice(input logic [15:8] x);
    logic [15:0] y = 16'h0000;
    y[$low(x) +: $size(x)] = x;
    return y;
  endfunction

  function automatic logic [15:0] lhs_bit_select(input logic [15:8] x);
    logic [15:0] y = 16'h0000;
    y[$high(x)] = 1'b1;
    return y;
  endfunction

  initial #1 begin
    $display("%h,%h,%0d|%h,%h,%h|%0d,%0d",
             slice_const_bounds(8'hC5),
             slice_indexed_bounds(8'h3A),
             query_sliced_arg(8'h55),
             lhs_const_slice(8'hA5),
             lhs_indexed_slice(8'h3C),
             lhs_bit_select(8'h00),
             $high(x), $size(x));
  end
endmodule
)");
  EXPECT_EQ(out, "c5,3a,808|a500,3c00,8000|3,4\n");
}

TEST(NonAnsiQueryInsideTest, CaseInsideMixedSignTolUniqueXPropAndIrCache) {
  constexpr std::string_view kSv = R"(
module top;
  logic signed [7:0] s_lo = -8'sd125;
  logic [7:0]        u_ok = 8'd11;
  int comb_mix, init_mix, uq1, uq2;
  bit p_pct;

  always_comb begin
    case (s_lo) inside
      8'h00:                 comb_mix = 1;
      [-8'sd125 +:- 8'sd10]: comb_mix = 2;
      default:               comb_mix = 0;
    endcase
  end

  initial #1 begin
    case (s_lo) inside
      8'h00:                 init_mix = 1;
      [-8'sd125 +:- 8'sd10]: init_mix = 2;
      default:               init_mix = 0;
    endcase
    unique case (u_ok) inside
      [8'd10 +:- 8'd2]: uq1 = 1;
    endcase
    unique case (s_lo) inside
      8'h00:                 uq2 = 1;
      [-8'sd125 +:- 8'sd10]: uq2 = 2;
    endcase
    p_pct = (-95 inside {[-100 +:% 10]});
    $display("MIX:%0d,%0d|UQ:%0d,%0d|PCT:%0d", init_mix, comb_mix, uq1, uq2, p_pct);
  end
endmodule
)";
  const std::string direct_out = RunAndCaptureStdout(kSv);
  EXPECT_EQ(direct_out, "MIX:2,2|UQ:1,2|PCT:1\n");

  // Binary IR cache schema v5 round-trip for tolerance ranges in `inside` / `case (...) inside`.
  auto compiled = frontend::CompileStringWithDiagnostics("tol_cache.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors());
  ASSERT_TRUE(compiled.design.has_value());
  const std::filesystem::path cache_path =
      std::filesystem::temp_directory_path() / "svpp_nonansi_tol_cache_v5_test.svir";
  auto saved = sim::SaveSimDesignCache(*compiled.design, cache_path, "tol_v5_fp");
  ASSERT_TRUE(saved.has_value()) << saved.error().message;
  EXPECT_EQ(saved->schema_version, sim::kIrCacheSchemaVersion);
  sim::IrCacheMetadata loaded_meta;
  auto loaded = sim::LoadSimDesignCache(cache_path, "tol_v5_fp", &loaded_meta);
  std::error_code ec;
  std::filesystem::remove(cache_path, ec);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  EXPECT_EQ(loaded_meta.schema_version, sim::kIrCacheSchemaVersion);
  sim::Kernel reloaded_kernel(*loaded);
  auto reloaded_res = reloaded_kernel.Run();
  ASSERT_TRUE(reloaded_res.has_value()) << reloaded_res.error().message;
  EXPECT_EQ(reloaded_res->stdout_text, direct_out);

  // X-Prop T-merge over `case (...) inside` tolerance ranges (signed + unsigned arms).
  auto xprop_design = frontend::CompileStringWithDiagnostics("tol_xprop.sv", R"(
module top;
  logic signed [7:0] sx;
  logic [7:0]        u_split;
  logic [3:0]        ys, yu;

  always_comb begin
    case (sx) inside
      8'h00:                 ys = 4'b0001;
      [-8'sd125 +:- 8'sd10]: ys = 4'b0101;
      default:               ys = 4'b0000;
    endcase
    case (u_split) inside
      [8'd10 +:- 8'd2]: yu = 4'b1010;
      default:          yu = 4'b1000;
    endcase
  end

  initial begin
    sx = 8'b1000_001x;
    u_split = 8'b0000_110x;
    #1 $display("XP:%b,%b", ys, yu);
  end
endmodule
)");
  ASSERT_FALSE(xprop_design.diagnostics.HasErrors());
  ASSERT_TRUE(xprop_design.design.has_value());
  sim::RunOptions xp_opts;
  xp_opts.xprop.mode = sim::XPropMode::kTMerge;
  sim::Kernel xp_kernel(*xprop_design.design, xp_opts);
  auto xp_res = xp_kernel.Run();
  ASSERT_TRUE(xp_res.has_value()) << xp_res.error().message;
  EXPECT_EQ(xp_res->stdout_text, "XP:0101,10x0\n");
}

}  // namespace
