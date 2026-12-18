/// @file svpp_m22_sched_force_program_test.cpp
/// @brief Wave 1 Matrix M22 (`SchedulingForceProgram`) conformance suite (M0-M3: 16 corners).
///
/// Covers:
///   M0: program_reactive_loopback (`SV-24.3-PROGRAM-REACTIVE`)
///   M1: program_implicit_exit     (`SV-24.3-PROGRAM-REACTIVE`)
///   M2: proc_assign_vs_force      (`SV-10.6-ASSIGN-FORCE-PREC`)
///   M3: release_net_vs_var        (`SV-10.6.2-RELEASE-NET-VAR`)

#include <string>
#include <string_view>

#include "svpp_m22_test_helpers.hpp"

namespace {

using namespace svpp::test::m22;

// =============================================================================
// M0: program_reactive_loopback (`SV-24.3-PROGRAM-REACTIVE`)
// =============================================================================

TEST(SvppM22SchedForceProgramTest, M0_R0_ProgramReactiveLoopback_ActiveNba) {
  constexpr std::string_view kSv = R"sv(
    program automatic tb_m0_r0(
      input logic clk,
      input logic [7:0] dut_q,
      input logic [7:0] comb_y,
      output logic [7:0] stim,
      output logic kick
    );
      initial begin
        stim = 8'd0;
        kick = 1'b0;
        @(posedge clk);
        $display("OBS1 t=%0t q=%0d", $time, dut_q);
        stim = 8'd5;
        kick <= 1'b1;
        #0;
        $display("RE_INACT t=%0t y=%0d kick=%0d", $time, comb_y, kick);
        @(posedge clk);
        $display("OBS2 t=%0t q=%0d y=%0d", $time, dut_q, comb_y);
        $finish;
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] dut_q = 8'd0;
      logic [7:0] stim;
      logic [7:0] comb_y;
      logic kick;
      always #5 clk = ~clk;
      always_ff @(posedge clk) dut_q <= dut_q + 8'd1;
      always_comb comb_y = stim + 8'd10;
      always @(posedge kick) $display("LOOPBACK_KICK t=%0t", $time);
      tb_m0_r0 u_tb(.clk(clk), .dut_q(dut_q), .comb_y(comb_y), .stim(stim), .kick(kick));
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "OBS1 t=5 q=1\n"
            "RE_INACT t=5 y=15 kick=0\n"
            "LOOPBACK_KICK t=5\n"
            "OBS2 t=15 q=2 y=15\n");
}

TEST(SvppM22SchedForceProgramTest, M0_R1_ProgramReactiveLoopback_ObservedReactive) {
  constexpr std::string_view kSv = R"sv(
    program tb_m0_r1(input logic go, output logic back);
      initial begin
        back = 1'b0;
        $display("3_REACTIVE go=%0d t=%0t", go, $time);
        back <= 1'b1;
        #0;
        $display("4_RE_INACTIVE back=%0d", back);
      end
    endprogram

    module top;
      logic go = 1'b0;
      logic back;
      tb_m0_r1 u_tb(.go(go), .back(back));
      always @(posedge back) $display("5_ACTIVE_LOOPBACK t=%0t", $time);
      initial begin
        $display("0_ACTIVE");
        go <= 1'b1;
        obs_p: assert #0 (1'b1) $display("2_OBSERVED");
        #0;
        $display("1_INACTIVE");
        #5;
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "0_ACTIVE\n"
            "1_INACTIVE\n"
            "2_OBSERVED\n"
            "3_REACTIVE go=1 t=0\n"
            "4_RE_INACTIVE back=0\n"
            "5_ACTIVE_LOOPBACK t=0\n");
}

TEST(SvppM22SchedForceProgramTest, M0_R2_ProgramReactiveLoopback_PreponedPostponed) {
  constexpr std::string_view kSv = R"sv(
    program tb_m0_r2(input logic clk, input logic [7:0] y, output logic [7:0] stim);
      initial begin
        stim = 8'd0;
        @(posedge clk);
        stim <= 8'd12;
        $strobe("POST_STROBE t=%0t stim=%0d y=%0d", $time, stim, y);
        @(posedge clk);
        $finish;
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] stim;
      logic [7:0] y;
      always #5 clk = ~clk;
      always_comb begin
        y = stim + 8'd30;
        if (stim == 8'd12) begin
          fin_ok: assert final (y == 8'd42) $display("FINAL_OK t=%0t", $time);
        end
      end
      tb_m0_r2 u_tb(.clk(clk), .y(y), .stim(stim));
      initial begin
        $monitor("MON t=%0t y=%0d", $time, y);
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcome(*res, "fin_ok", AssertionOutcome::kPass), 1u);
  EXPECT_NE(res->stdout_text.find("FINAL_OK t=5\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("POST_STROBE t=5 stim=12 y=42\n"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("MON t=5 y=42\n"), std::string::npos) << res->stdout_text;
}

TEST(SvppM22SchedForceProgramTest, M0_R3_ProgramReactiveLoopback_ParallelParity) {
  constexpr std::string_view kSv = R"sv(
    program tb_m0_r3(input logic clk, input logic [7:0] sum, output logic [7:0] base);
      initial begin
        base = 8'd1;
        @(posedge clk);
        $display("P1 t=%0t sum=%0d", $time, sum);
        base <= 8'd10;
        #0;
        $strobe("S1 t=%0t sum=%0d", $time, sum);
        @(posedge clk);
        $display("P2 t=%0t sum=%0d", $time, sum);
        $finish;
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] base;
      logic [7:0] lane0, lane1, lane2, lane3, sum;
      always #5 clk = ~clk;
      assign lane0 = base + 8'd1;
      assign lane1 = base + 8'd2;
      assign lane2 = base + 8'd3;
      assign lane3 = base + 8'd4;
      assign sum = lane0 + lane1 + lane2 + lane3;
      tb_m0_r3 u_tb(.clk(clk), .sum(sum), .base(base));
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv,
                             "P1 t=5 sum=14\n"
                             "S1 t=5 sum=50\n"
                             "P2 t=15 sum=50\n");
}

// =============================================================================
// M1: program_implicit_exit (`SV-24.3-PROGRAM-REACTIVE`)
// =============================================================================

TEST(SvppM22SchedForceProgramTest, M1_R0_ProgramImplicitExit_ActiveNba) {
  constexpr std::string_view kSv = R"sv(
    program automatic tb_m1_r0(input logic clk, input logic [7:0] cnt);
      int bg_hits;
      initial begin
        bg_hits = 0;
        fork
          forever begin
            @(posedge clk);
            bg_hits = bg_hits + 1;
            $display("BG=%0d t=%0t", bg_hits, $time);
          end
        join_none
        @(posedge clk);
        @(posedge clk);
        $display("PROG_END t=%0t cnt=%0d", $time, cnt);
        // No $exit and no $finish: implicit program exit must terminate simulation!
      end
      final begin
        $display("PROG_FINAL t=%0t", $time);
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] cnt = 8'd0;
      always #5 clk = ~clk;
      always_ff @(posedge clk) cnt <= cnt + 8'd1;
      tb_m1_r0 u_tb(.clk(clk), .cnt(cnt));
      final begin
        $display("TOP_FINAL t=%0t cnt=%0d", $time, cnt);
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, BackendKind::kCpuScalar, 1u, 500u);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_FALSE(res->hit_time_limit);
  EXPECT_EQ(res->end_time, 15u);
  EXPECT_NE(res->stdout_text.find("PROG_END t=15 cnt=2\n"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("BG=3"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("PROG_FINAL t=15\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("TOP_FINAL t=15 cnt=2\n"), std::string::npos) << res->stdout_text;
}

TEST(SvppM22SchedForceProgramTest, M1_R1_ProgramImplicitExit_ObservedReactive) {
  constexpr std::string_view kSv = R"sv(
    program automatic prog_early(input logic clk);
      initial begin
        fork
          forever begin
            @(posedge clk);
            $display("EARLY_BG t=%0t", $time);
          end
        join_none
        @(posedge clk);
        $display("EARLY_EXIT t=%0t", $time);
        $exit;
      end
    endprogram

    program automatic prog_late(input logic clk, input logic [7:0] cnt);
      initial begin
        @(posedge clk);
        @(posedge clk);
        @(posedge clk);
        $display("LATE_DONE t=%0t cnt=%0d", $time, cnt);
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] cnt = 8'd0;
      always #5 clk = ~clk;
      always_ff @(posedge clk) cnt <= cnt + 8'd1;
      prog_early u_p1(.clk(clk));
      prog_late u_p2(.clk(clk), .cnt(cnt));
    endmodule
  )sv";

  const auto res = RunSv(kSv, BackendKind::kCpuScalar, 1u, 500u);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_FALSE(res->hit_time_limit);
  EXPECT_EQ(res->end_time, 25u);
  EXPECT_NE(res->stdout_text.find("EARLY_EXIT t=5\n"), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.find("EARLY_BG t=15"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("LATE_DONE t=25 cnt=3\n"), std::string::npos) << res->stdout_text;
}

TEST(SvppM22SchedForceProgramTest, M1_R2_ProgramImplicitExit_PreponedPostponed) {
  constexpr std::string_view kSv = R"sv(
    program automatic tb_m1_r2(input logic clk, input logic [7:0] echoed, output logic [7:0] out_v);
      initial begin
        out_v = 8'h00;
        @(posedge clk);
        out_v <= 8'hA7;
        $strobe("EXIT_STROBE t=%0t out_v=%0h echoed=%0h", $time, out_v, echoed);
        // Implicit exit right after scheduling Re-NBA + $strobe!
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] out_v;
      logic [7:0] echoed;
      always #5 clk = ~clk;
      always_comb begin
        echoed = out_v ^ 8'h0F;
        if (out_v == 8'hA7) begin
          fin_exit: assert final (echoed == 8'hA8) $display("FINAL_ECHO t=%0t", $time);
        end
      end
      tb_m1_r2 u_tb(.clk(clk), .echoed(echoed), .out_v(out_v));
    endmodule
  )sv";

  const auto res = RunSv(kSv, BackendKind::kCpuScalar, 1u, 500u);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_FALSE(res->hit_time_limit);
  EXPECT_EQ(res->end_time, 5u);
  EXPECT_EQ(CountOutcome(*res, "fin_exit", AssertionOutcome::kPass), 1u);
  EXPECT_NE(res->stdout_text.find("FINAL_ECHO t=5\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("EXIT_STROBE t=5 out_v=a7 echoed=a8\n"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppM22SchedForceProgramTest, M1_R3_ProgramImplicitExit_ParallelParity) {
  constexpr std::string_view kSv = R"sv(
    program automatic tb_m1_r3(input logic clk, input logic [7:0] acc, output logic [7:0] seed);
      initial begin
        seed = 8'd3;
        @(posedge clk);
        seed <= 8'd7;
        @(posedge clk);
        $strobe("IMP_END t=%0t acc=%0d", $time, acc);
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] seed;
      logic [7:0] p0, p1, p2, acc;
      always #5 clk = ~clk;
      assign p0 = seed + 8'd1;
      assign p1 = seed + 8'd2;
      assign p2 = seed + 8'd3;
      assign acc = p0 + p1 + p2;
      tb_m1_r3 u_tb(.clk(clk), .acc(acc), .seed(seed));
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv, "IMP_END t=15 acc=27\n", 500u);
}

// =============================================================================
// M2: proc_assign_vs_force (`SV-10.6-ASSIGN-FORCE-PREC`)
// =============================================================================

TEST(SvppM22SchedForceProgramTest, M2_R0_ProcAssignVsForce_ActiveNba) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] a, b, c, q;
      initial begin
        a = 8'h10; b = 8'h05; c = 8'h30; q = 8'h01;
        assign q = a + b;
        q = 8'h99;
        q <= 8'h88;
        #1;
        $display("PA=%0h", q);

        // Dynamic force RHS overrides procedural assign and tracks `c`.
        force q = c + 8'h01;
        $display("F1=%0h", q);
        c = 8'h40;
        a = 8'h20;
        #1;
        $display("F2=%0h", q);

        // Releasing force immediately re-establishes active procedural assign (`a + b = 0x25`).
        release q;
        $display("REL_PA=%0h", q);

        // `deassign` while another `force` is active does NOT cancel the force;
        // subsequent `release` then holds the forced value per IEEE §10.6.2!
        force q = 8'hEE;
        deassign q;
        a = 8'h70;
        #1;
        $display("DEAS_FORCED=%0h", q);
        release q;
        $display("REL_HELD=%0h", q);
        q = 8'h55;
        $display("NORM=%0h", q);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "PA=15\n"
            "F1=31\n"
            "F2=41\n"
            "REL_PA=25\n"
            "DEAS_FORCED=ee\n"
            "REL_HELD=ee\n"
            "NORM=55\n");
}

TEST(SvppM22SchedForceProgramTest, M2_R1_ProcAssignVsForce_ObservedReactive) {
  constexpr std::string_view kSv = R"sv(
    program tb_m2_r1(input logic clk);
      initial begin
        @(posedge clk);
        force top.q = 8'hC3;
        #0;
        $display("RE_FORCED t=%0t q=%0h", $time, top.q);
        @(posedge clk);
        release top.q;
        #0;
        $display("RE_RESTORED t=%0t q=%0h", $time, top.q);
        $finish;
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] a = 8'h10, b = 8'h04, q = 8'h00;
      always #5 clk = ~clk;
      tb_m2_r1 u_tb(.clk(clk));
      initial begin
        assign q = a + b;
        @(posedge clk);
        a = 8'h30;
        obs_pa: assert #0 (q == 8'h34);
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcome(*res, "obs_pa", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(res->stdout_text,
            "RE_FORCED t=5 q=c3\n"
            "RE_RESTORED t=15 q=34\n");
}

TEST(SvppM22SchedForceProgramTest, M2_R2_ProcAssignVsForce_PreponedPostponed) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] a = 8'h05, b = 8'h03, q = 8'h00;
      initial begin
        $monitor("MON t=%0t q=%0h", $time, q);
        assign q = a + b;
        $strobe("ST0 t=%0t q=%0h", $time, q);
        #5;
        force q = 8'hAA;
        a = 8'h20;
        $strobe("ST5 t=%0t q=%0h", $time, q);
        fin_f: assert final (q == 8'hAA);
        #5;
        release q;
        $strobe("ST10 t=%0t q=%0h", $time, q);
        fin_r: assert final (q == 8'h23);
        #5;
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcome(*res, "fin_f", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcome(*res, "fin_r", AssertionOutcome::kPass), 1u);
  EXPECT_NE(res->stdout_text.find("ST0 t=0 q=8\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("ST5 t=5 q=aa\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("ST10 t=10 q=23\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("MON t=10 q=23\n"), std::string::npos) << res->stdout_text;
}

TEST(SvppM22SchedForceProgramTest, M2_R3_ProcAssignVsForce_ParallelParity) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] a = 8'h10, b = 8'h02, c = 8'h04, q = 8'h00;
      wire [7:0] w0, w1, w2;
      assign w0 = a + 8'h01;
      assign w1 = b + 8'h01;
      assign w2 = w0 + w1;
      initial begin
        #1;
        assign q = w2 + c;
        $display("A=%0h", q);
        force q = 8'hF0;
        a = 8'h20;
        #1;
        $display("B=%0h", q);
        release q;
        $display("C=%0h", q);
        deassign q;
        a = 8'h30;
        #1;
        $display("D=%0h", q);
        $finish;
      end
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv,
                             "A=18\n"
                             "B=f0\n"
                             "C=28\n"
                             "D=28\n");
}

// =============================================================================
// M3: release_net_vs_var (`SV-10.6.2-RELEASE-NET-VAR`)
// =============================================================================

TEST(SvppM22SchedForceProgramTest, M3_R0_ReleaseNetVsVar_ActiveNba) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] a = 8'h10;
      wire  [7:0] w_net;
      logic [7:0] v_reg = 8'h11;
      logic [7:0] v_comb;

      assign w_net = a + 8'h01;
      always_comb v_comb = a + 8'h02;

      initial begin
        #1;
        $display("INIT net=%0h reg=%0h comb=%0h", w_net, v_reg, v_comb);
        force w_net  = 8'hEE;
        force v_reg  = 8'hDD;
        force v_comb = 8'hCC;
        #1;
        a = 8'h20;
        v_reg = 8'h22;
        v_reg <= 8'h33;
        #1;
        $display("FORCED net=%0h reg=%0h comb=%0h", w_net, v_reg, v_comb);

        // IEEE §10.6.2: releasing net IMMEDIATELY restores continuous driver (0x21);
        // releasing variables (without proc assign) HOLDS forced values (0xdd, 0xcc)!
        release w_net;
        release v_reg;
        release v_comb;
        $display("REL_IMM net=%0h reg=%0h comb=%0h", w_net, v_reg, v_comb);

        #1;
        $display("REL_HOLD net=%0h reg=%0h comb=%0h", w_net, v_reg, v_comb);

        // Next procedural write / always_comb re-trigger updates the released variables!
        v_reg = 8'h44;
        a = 8'h30;
        #1;
        $display("NEXT net=%0h reg=%0h comb=%0h", w_net, v_reg, v_comb);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "INIT net=11 reg=11 comb=12\n"
            "FORCED net=ee reg=dd comb=cc\n"
            "REL_IMM net=21 reg=dd comb=cc\n"
            "REL_HOLD net=21 reg=dd comb=cc\n"
            "NEXT net=31 reg=44 comb=32\n");
}

TEST(SvppM22SchedForceProgramTest, M3_R1_ReleaseNetVsVar_ObservedReactive) {
  constexpr std::string_view kSv = R"sv(
    program tb_m3_r1(input logic clk);
      initial begin
        @(posedge clk);
        force top.w_net = 8'hAA;
        force top.v_reg = 8'hBB;
        @(posedge clk);
        release top.w_net;
        release top.v_reg;
        $display("RE_REL t=%0t net=%0h var=%0h", $time, top.w_net, top.v_reg);
        @(posedge clk);
        $display("RE_NEXT t=%0t net=%0h var=%0h", $time, top.w_net, top.v_reg);
        $finish;
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] src = 8'h10;
      wire  [7:0] w_net;
      logic [7:0] v_reg = 8'h01;
      always #5 clk = ~clk;
      assign w_net = src + 8'h05;
      always_ff @(posedge clk) begin
        src <= src + 8'h10;
        v_reg <= src;
      end
      tb_m3_r1 u_tb(.clk(clk));
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // t=5 NBA: src=0x20, v_reg=0x10; Reactive forces w_net=0xAA, v_reg=0xBB.
  // t=15 NBA: src=0x30, v_reg=0x20 (blocked by force); Reactive releases both:
  //   w_net immediately becomes src+5 = 0x35; v_reg holds forced 0xBB!
  // t=25 NBA: src=0x40, v_reg=0x30 (now unforced -> writes 0x30!); w_net=0x45!
  EXPECT_EQ(res->stdout_text,
            "RE_REL t=15 net=35 var=bb\n"
            "RE_NEXT t=25 net=45 var=30\n");
}

TEST(SvppM22SchedForceProgramTest, M3_R2_ReleaseNetVsVar_PreponedPostponed) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] src = 8'h10;
      wire  [7:0] w_net;
      logic [7:0] v_reg = 8'h01;
      assign w_net = src + 8'h01;
      initial begin
        $monitor("MON t=%0t net=%0h var=%0h", $time, w_net, v_reg);
        #5;
        force w_net = 8'hFE;
        force v_reg = 8'hED;
        src = 8'h40;
        v_reg = 8'h02;
        $strobe("ST5 t=%0t net=%0h var=%0h", $time, w_net, v_reg);
        #5;
        release w_net;
        release v_reg;
        $strobe("ST10 t=%0t net=%0h var=%0h", $time, w_net, v_reg);
        fin_nv: assert final (w_net == 8'h41 && v_reg == 8'hED);
        #5;
        v_reg = 8'h77;
        $strobe("ST15 t=%0t net=%0h var=%0h", $time, w_net, v_reg);
        #1;
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcome(*res, "fin_nv", AssertionOutcome::kPass), 1u);
  EXPECT_NE(res->stdout_text.find("ST5 t=5 net=fe var=ed\n"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("ST10 t=10 net=41 var=ed\n"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("ST15 t=15 net=41 var=77\n"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppM22SchedForceProgramTest, M3_R3_ReleaseNetVsVar_ParallelParity) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] a = 8'h08, b = 8'h04;
      wire  [7:0] n0, n1, n2;
      logic [7:0] v0 = 8'h01, v1 = 8'h02;
      assign n0 = a + 8'h01;
      assign n1 = b + 8'h02;
      assign n2 = n0 + n1;
      initial begin
        #1;
        force n2 = 8'hAA;
        force v0 = 8'hBB;
        force v1 = 8'hCC;
        a = 8'h10;
        b = 8'h20;
        v0 = 8'h05;
        #1;
        release n2;
        release v0;
        release v1;
        $display("REL n2=%0h v0=%0h v1=%0h", n2, v0, v1);
        v0 = 8'h09;
        #1;
        $display("END n2=%0h v0=%0h v1=%0h", n2, v0, v1);
        $finish;
      end
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv,
                             "REL n2=33 v0=bb v1=cc\n"
                             "END n2=33 v0=9 v1=cc\n");
}

}  // namespace
