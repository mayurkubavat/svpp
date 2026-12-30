// =============================================================================
// tests/sim/svpp_net_struct_alias_test.cpp — IEEE 1800-2023 §6.8 / §10.11
//                                            Net Packed-Struct Default Init &
//                                            Unpacked Struct-Net Array Alias Suite
// =============================================================================

#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace svpp::sim {
namespace {

void RunAndExpectStdoutBothBackends(std::string_view filename, std::string_view src,
                                    std::string_view expected_stdout) {
  const auto design = frontend::CompileString(std::string(filename), std::string(src));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  for (BackendKind backend : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = 4;
    Kernel kernel(*design, opts);
    const auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text, expected_stdout);
  }
}

TEST(SvppNetStructAliasTest, PackedStructNetDefaultInitAllNetKinds) {
  constexpr std::string_view kSv = R"sv(
module top;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pkt4_t;

  typedef struct packed {
    logic [7:0] tag;
    bit   [7:0] id;
  } pkt_mix_t;

  typedef struct packed {
    bit [7:0] x;
    bit [7:0] y;
  } pkt2_t;

  wire    pkt4_t    w4;
  tri     pkt4_t    t4;
  wand    pkt4_t    wa4;
  wor     pkt4_t    wo4;
  tri0    pkt4_t    t0_4;
  tri1    pkt4_t    t1_4;
  supply0 pkt4_t    s0_4;
  supply1 pkt4_t    s1_4;
  trireg  pkt4_t    tr4;

  wire    pkt_mix_t wm;
  tri     pkt_mix_t tm;
  wand    pkt_mix_t wam;
  wor     pkt_mix_t wom;
  tri0    pkt_mix_t t0_m;
  tri1    pkt_mix_t t1_m;
  supply0 pkt_mix_t s0_m;
  supply1 pkt_mix_t s1_m;
  trireg  pkt_mix_t trm;

  supply0 pkt2_t    s0_2;
  supply1 pkt2_t    s1_2;
  tri0    pkt2_t    t0_2;
  tri1    pkt2_t    t1_2;

  initial begin
    #1;
    $display("P4 w=%04h t=%04h wa=%04h wo=%04h t0=%04h t1=%04h s0=%04h s1=%04h tr=%04h",
             w4, t4, wa4, wo4, t0_4, t1_4, s0_4, s1_4, tr4);
    $display("PM w=%04h t=%04h wa=%04h wo=%04h t0=%04h t1=%04h s0=%04h s1=%04h tr=%04h",
             wm, tm, wam, wom, t0_m, t1_m, s0_m, s1_m, trm);
    $display("PM_FIELDS wt=%02h wi=%02h s0t=%02h s0i=%02h s1t=%02h s1i=%02h",
             wm.tag, wm.id, s0_m.tag, s0_m.id, s1_m.tag, s1_m.id);
    $display("P2 s0=%04h s1=%04h t0=%04h t1=%04h", s0_2, s1_2, t0_2, t1_2);
    $finish;
  end
endmodule
)sv";

  RunAndExpectStdoutBothBackends(
      "net_struct_defaults.sv", kSv,
      "P4 w=zzzz t=zzzz wa=zzzz wo=zzzz t0=0000 t1=ffff s0=0000 s1=ffff tr=xxxx\n"
      "PM w=zzzz t=zzzz wa=zzzz wo=zzzz t0=0000 t1=ffff s0=0000 s1=ffff tr=xxxx\n"
      "PM_FIELDS wt=zz wi=zz s0t=00 s0i=00 s1t=ff s1i=ff\n"
      "P2 s0=0000 s1=ffff t0=0000 t1=ffff\n");
}

TEST(SvppNetStructAliasTest, UnpackedStructNetArrayAliasPropagatesWithoutContention) {
  constexpr std::string_view kSv = R"sv(
module top;
  typedef struct packed {
    logic [7:0] tag;
    bit   [7:0] id;
  } pkt_t;

  wire pkt_t arr[3];
  alias arr[0] = arr[1];

  logic       en0 = 1'b1;
  logic       en1 = 1'b0;
  logic [15:0] drv0 = 16'hA53C;
  logic [15:0] drv1 = 16'h7E19;

  assign arr[0] = en0 ? drv0 : 16'hzzzz;
  assign arr[1] = en1 ? drv1 : 16'hzzzz;

  // Wired-AND and Wired-OR unpacked packed-struct net array aliases.
  wand pkt_t wa[3];
  alias wa[0] = wa[1];
  logic       wa_en1 = 1'b0;
  logic [15:0] wa_d0 = 16'hF0AA;
  logic [15:0] wa_d1 = 16'h0FAA;
  assign wa[0] = wa_d0;
  assign wa[1] = wa_en1 ? wa_d1 : 16'hzzzz;

  wor pkt_t wo[3];
  alias wo[0] = wo[1];
  logic       wo_en1 = 1'b0;
  logic [15:0] wo_d0 = 16'hF000;
  logic [15:0] wo_d1 = 16'h00A5;
  assign wo[0] = wo_d0;
  assign wo[1] = wo_en1 ? wo_d1 : 16'hzzzz;

  initial begin
    #1;
    $display("S1 a0=%04h a1=%04h a1t=%02h a1i=%02h a2=%04h",
             arr[0], arr[1], arr[1].tag, arr[1].id, arr[2]);
    $display("W1 wa0=%04h wa1=%04h wa2=%04h wo0=%04h wo1=%04h wo2=%04h",
             wa[0], wa[1], wa[2], wo[0], wo[1], wo[2]);

    // Reverse direction on wire alias; enable second driver on wand/wor aliases.
    en0 = 1'b0;
    en1 = 1'b1;
    wa_en1 = 1'b1;
    wo_en1 = 1'b1;
    #1;
    $display("S2 a0=%04h a1=%04h a2=%04h", arr[0], arr[1], arr[2]);
    $display("W2 wa0=%04h wa1=%04h wo0=%04h wo1=%04h", wa[0], wa[1], wo[0], wo[1]);

    // Release both wire alias drivers -> float cleanly back to Z.
    en1 = 1'b0;
    #1;
    $display("S3 a0=%04h a1=%04h a2=%04h", arr[0], arr[1], arr[2]);

    // Genuine dual-driver contention on wire alias -> strong X.
    en0 = 1'b1;
    en1 = 1'b1;
    drv0 = 16'hF0F0;
    drv1 = 16'h0F0F;
    #1;
    $display("S4 a0=%04h a1=%04h", arr[0], arr[1]);
    $finish;
  end
endmodule
)sv";

  RunAndExpectStdoutBothBackends("net_struct_array_alias.sv", kSv,
                                 "S1 a0=a53c a1=a53c a1t=a5 a1i=3c a2=zzzz\n"
                                 "W1 wa0=f0aa wa1=f0aa wa2=zzzz wo0=f000 wo1=f000 wo2=zzzz\n"
                                 "S2 a0=7e19 a1=7e19 a2=zzzz\n"
                                 "W2 wa0=00aa wa1=00aa wo0=f0a5 wo1=f0a5\n"
                                 "S3 a0=zzzz a1=zzzz a2=zzzz\n"
                                 "S4 a0=xxxx a1=xxxx\n");
}

TEST(SvppNetStructAliasTest, PureTwoStatePackedStructNetArrayAliasNoPhantomStrongZero) {
  constexpr std::string_view kSv = R"sv(
module top;
  typedef struct packed {
    bit [7:0] a;
    bit [7:0] b;
  } pkt2_t;

  wire pkt2_t arr2[3];
  alias arr2[0] = arr2[1];

  pkt2_t drv = '{a: 8'hA5, b: 8'h3C};
  assign arr2[0] = drv;

  initial begin
    #1;
    $display("T1 a0=%04h a1=%04h a1a=%02h a1b=%02h a2=%04h",
             arr2[0], arr2[1], arr2[1].a, arr2[1].b, arr2[2]);
    drv = '{a: 8'h5A, b: 8'hC3};
    #1;
    $display("T2 a0=%04h a1=%04h a2=%04h", arr2[0], arr2[1], arr2[2]);
    $finish;
  end
endmodule
)sv";

  RunAndExpectStdoutBothBackends("net_struct_2state_alias.sv", kSv,
                                 "T1 a0=a53c a1=a53c a1a=a5 a1b=3c a2=0000\n"
                                 "T2 a0=5ac3 a1=5ac3 a2=0000\n");
}

TEST(SvppNetStructAliasTest, VariableAndUserNettypeStructDefaultsRemainIntact) {
  constexpr std::string_view kSv = R"sv(
module top;
  typedef struct packed {
    logic [7:0] tag;
    bit   [7:0] id;
  } pkt_mix_t;

  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pkt4_t;

  typedef struct packed {
    bit [7:0] x;
    bit [7:0] y;
  } pkt2_t;

  typedef struct {
    int         a = 42;
    logic [7:0] b = 8'h5A;
    logic [3:0] c;
    bit   [3:0] d;
  } cfg_t;

  nettype pkt_mix_t udn_pkt_net;

  pkt_mix_t   v_mix;
  pkt_mix_t   v_mix_arr[2];
  pkt4_t      v4;
  pkt2_t      v2;
  cfg_t       v_cfg;
  cfg_t       v_cfg_arr[2];
  udn_pkt_net u_net;

  initial begin
    #1;
    $display("VAR mix=%04h mix_arr=%04h/%04h v4=%04h v2=%04h",
             v_mix, v_mix_arr[0], v_mix_arr[1], v4, v2);
    $display("CFG a=%0d b=%02h c=%01h d=%01h arr1=%0d/%02h",
             v_cfg.a, v_cfg.b, v_cfg.c, v_cfg.d, v_cfg_arr[1].a, v_cfg_arr[1].b);
    $display("UDN tag=%02h id=%02h", u_net.tag, u_net.id);
    $finish;
  end
endmodule
)sv";

  RunAndExpectStdoutBothBackends("var_udn_struct_defaults.sv", kSv,
                                 "VAR mix=xx00 mix_arr=xx00/xx00 v4=xxxx v2=0000\n"
                                 "CFG a=42 b=5a c=x d=0 arr1=42/5a\n"
                                 "UDN tag=xx id=00\n");
}

TEST(SvppNetStructAliasTest, UnpackedNetArrayMultiDriverResolutionAndParity) {
  constexpr std::string_view kSv = R"sv(
module top;
  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } pkt_t;

  wire pkt_t w_arr [0:2];
  wand pkt_t wa_arr [0:1];
  wor  pkt_t wo_arr [0:1];
  wire [7:0] conflict_arr [0:1];

  logic en_conflict = 1'b0;
  assign w_arr[0]        = '{hi: 4'hA, lo: 4'h5};
  assign w_arr[0]        = 8'hzz;
  assign wa_arr[0]       = '{hi: 4'b1100, lo: 4'b1010};
  assign wa_arr[0]       = '{hi: 4'b1010, lo: 4'b1100};
  assign wo_arr[0]       = '{hi: 4'b1100, lo: 4'b0011};
  assign wo_arr[0]       = '{hi: 4'b0101, lo: 4'b1010};
  assign conflict_arr[0] = 8'hF0;
  assign conflict_arr[0] = en_conflict ? 8'h0F : 8'hzz;

  initial begin
    #1;
    $display("M1 w0=%02h w1=%02h wa0=%08b wa1=%02h wo0=%08b wo1=%02h c0=%02h c1=%02h",
             w_arr[0], w_arr[1], wa_arr[0], wa_arr[1], wo_arr[0], wo_arr[1],
             conflict_arr[0], conflict_arr[1]);
    en_conflict = 1'b1;
    #1;
    $display("M2 c0=%02h", conflict_arr[0]);
    en_conflict = 1'b0;
    #1;
    $display("M3 c0=%02h", conflict_arr[0]);
    $finish;
  end
endmodule
)sv";

  RunAndExpectStdoutBothBackends(
      "unpacked_net_array_multidrv.sv", kSv,
      "M1 w0=a5 w1=zz wa0=10001000 wa1=zz wo0=11011011 wo1=zz c0=f0 c1=zz\n"
      "M2 c0=xx\n"
      "M3 c0=f0\n");
}

TEST(SvppNetStructAliasTest, ConcatPartialSlicePortAndAscendingIndexedInoutSlices) {
  constexpr std::string_view kSv = R"sv(
module drv4(input logic [3:0] d, output logic [3:0] y);
  assign y = d;
endmodule

module drv5(input logic [4:0] d, output logic [4:0] y);
  assign y = d;
endmodule

module asc_io(inout wire [0:7] io, inout wire [0:7] io_minus);
  assign io[0:3]          = 4'hA;
  assign io[4 +: 4]       = 4'h5;
  assign io_minus[3 -: 4] = 4'hC;
  assign io_minus[7 -: 4] = 4'h3;
endmodule

module top;
  logic [3:0] lo_in;
  logic [4:0] hi_in;
  wire  [7:0] bus;
  wire        aux;
  wire  [0:7] asc_bus;
  wire  [0:7] asc_minus;

  drv5   u_hi (.d(hi_in), .y({bus[7:4], aux}));
  drv4   u_lo (.d(lo_in), .y(bus[3:0]));
  asc_io u_io (.io(asc_bus), .io_minus(asc_minus));

  initial begin
    hi_in = 5'b1011_1;
    lo_in = 4'h3;
    #1;
    $display("P1 bus=%02h aux=%0b asc=%02h asc_m=%02h", bus, aux, asc_bus, asc_minus);
    lo_in = 4'hC;
    #1;
    $display("P2 bus=%02h aux=%0b", bus, aux);
    $finish;
  end
endmodule
)sv";

  RunAndExpectStdoutBothBackends("concat_slice_and_asc_inout.sv", kSv,
                                 "P1 bus=b3 aux=1 asc=a5 asc_m=c3\n"
                                 "P2 bus=bc aux=1\n");
}

TEST(SvppNetStructAliasTest, ConcatAssignDelayAppliesOnceNotDoubled) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ps
module top;
  logic [7:0] a = 8'h10;
  logic [7:0] b = 8'h02;
  wire  [3:0] w1;
  wire  [3:0] w2;

  assign #5 {w1, w2} = a + b;

  initial begin
    #6;
    $display("T6 w1=%h w2=%h", w1, w2);
    a = 8'hA0;
    b = 8'h05;
    #4;
    $display("T10 w1=%h w2=%h", w1, w2);
    #2;
    $display("T12 w1=%h w2=%h", w1, w2);
    $finish;
  end
endmodule
)sv";

  RunAndExpectStdoutBothBackends("concat_assign_single_delay.sv", kSv,
                                 "T6 w1=1 w2=2\n"
                                 "T10 w1=1 w2=2\n"
                                 "T12 w1=a w2=5\n");
}

}  // namespace
}  // namespace svpp::sim
