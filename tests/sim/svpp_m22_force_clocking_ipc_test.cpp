/// @file svpp_m22_force_clocking_ipc_test.cpp
/// @brief Wave 1 Matrix M22 (`SchedulingForceProgram`) conformance suite (M4-M7: 16 corners).
///
/// Covers:
///   M4: force_slice_struct_xmr    (`SV-10.6-ASSIGN-FORCE-PREC`)
///   M5: clocking_1step_skews      (`SV-14.4-CLOCKING-SKEWS-1STEP`)
///   M6: seq_triggered_endpoint    (`SV-9.4.2-SEQ-TRIGGERED-EVT`)
///   M7: wait_order_cross_region   (`SV-15.5.4-WAIT-ORDER-REACTIVE`)

#include <string>
#include <string_view>

#include "svpp_m22_test_helpers.hpp"

namespace {

using namespace svpp::test::m22;

// =============================================================================
// M4: force_slice_struct_xmr (`SV-10.6-ASSIGN-FORCE-PREC`)
// =============================================================================

TEST(SvppM22SchedForceProgramTest, M4_R0_ForceSliceStructXmr_ActiveNba) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [3:0] tag;
      logic [7:0] payload;
    } pkt_t;

    module sub_leaf(input logic [7:0] drv, output wire [7:0] bus);
      assign bus = drv;
      logic [7:0] reg_bus = 8'h12;
      pkt_t pkt = '{tag: 4'h3, payload: 8'h45};
    endmodule

    module dut_mid(input logic [7:0] drv, output wire [7:0] bus);
      sub_leaf u_sub(.drv(drv), .bus(bus));
    endmodule

    module top;
      logic [7:0] drv = 8'h12;
      wire  [7:0] bus;
      dut_mid u_dut(.drv(drv), .bus(bus));

      initial begin
        #1;
        // 1. Constant part-select force on net: bus[3:0]=4'hA while bus[7:4] tracks `drv`!
        force u_dut.u_sub.bus[3:0] = 4'hA;
        drv = 8'h74;
        #1;
        $display("NET_SLICE=%0h", bus);

        // 2. Single bit-select force on net bit 7 -> 0x7A | 0x80 = 0xFA.
        force u_dut.u_sub.bus[7] = 1'b1;
        $display("NET_BIT_IMM=%0h", u_dut.u_sub.bus);
        #0;
        $display("NET_BIT_PROP=%0h", bus);
        release u_dut.u_sub.bus[7];
        release u_dut.u_sub.bus[3:0];
        $display("NET_REL_IMM=%0h", u_dut.u_sub.bus);
        #0;
        $display("NET_REL_PROP=%0h", bus);

        // 3. Part-select force/release on hierarchical variable: upper nibble stays writable,
        //    lower nibble holds forced value 4'h9 after release!
        force u_dut.u_sub.reg_bus[3:0] = 4'h9;
        u_dut.u_sub.reg_bus = 8'h56;
        $display("VAR_SLICE=%0h", u_dut.u_sub.reg_bus);
        release u_dut.u_sub.reg_bus[3:0];
        $display("VAR_REL=%0h", u_dut.u_sub.reg_bus);

        // 4. Packed struct field force/release via hierarchical XMR!
        force u_dut.u_sub.pkt.tag = 4'hE;
        u_dut.u_sub.pkt = '{tag: 4'h1, payload: 8'h99};
        $display("PKT_F tag=%0h pay=%0h", u_dut.u_sub.pkt.tag, u_dut.u_sub.pkt.payload);
        release u_dut.u_sub.pkt.tag;
        $display("PKT_R tag=%0h pay=%0h", u_dut.u_sub.pkt.tag, u_dut.u_sub.pkt.payload);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "NET_SLICE=7a\n"
            "NET_BIT_IMM=fa\n"
            "NET_BIT_PROP=fa\n"
            "NET_REL_IMM=74\n"
            "NET_REL_PROP=74\n"
            "VAR_SLICE=59\n"
            "VAR_REL=59\n"
            "PKT_F tag=e pay=99\n"
            "PKT_R tag=e pay=99\n");
}

TEST(SvppM22SchedForceProgramTest, M4_R1_ForceSliceStructXmr_ObservedReactive) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [3:0] hi;
      logic [3:0] lo;
    } pair_t;

    module leaf(input logic [7:0] d, output wire [7:0] w);
      assign w = d;
      pair_t p = '{hi: 4'h1, lo: 4'h2};
    endmodule

    program tb_m4_r1(input logic clk);
      initial begin
        @(posedge clk);
        force top.u_leaf.w[3:0] = 4'hF;
        force top.u_leaf.p.hi = 4'hD;
        #0;
        $display("RE_F w=%0h p=%0h", top.u_leaf.w, top.u_leaf.p);
        @(posedge clk);
        release top.u_leaf.w[3:0];
        release top.u_leaf.p.hi;
        #0;
        $display("RE_R w=%0h p=%0h", top.u_leaf.w, top.u_leaf.p);
        $finish;
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] d = 8'h34;
      wire  [7:0] w;
      always #5 clk = ~clk;
      leaf u_leaf(.d(d), .w(w));
      tb_m4_r1 u_tb(.clk(clk));
      always_ff @(posedge clk) d <= d + 8'h10;
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // t=5 NBA: d=0x44; Reactive forces w[3:0]=0xF -> w=0x4F, p.hi=0xD -> p=0xD2.
  // t=15 NBA: d=0x54; Reactive releases w[3:0] -> w=0x54 (net restores!), p.hi holds 0xD -> p=0xD2.
  EXPECT_EQ(res->stdout_text,
            "RE_F w=4f p=d2\n"
            "RE_R w=54 p=d2\n");
}

TEST(SvppM22SchedForceProgramTest, M4_R2_ForceSliceStructXmr_PreponedPostponed) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [3:0] hi;
      logic [3:0] lo;
    } byte_s;

    module sub(input logic [7:0] in_v, output wire [7:0] out_v);
      assign out_v = in_v;
      byte_s st = '{hi: 4'h2, lo: 4'h3};
    endmodule

    module top;
      logic [7:0] in_v = 8'h61;
      wire  [7:0] out_v;
      sub u_sub(.in_v(in_v), .out_v(out_v));
      always_comb begin
        if (out_v == 8'h8B) begin
          fin_s5: assert final (out_v == 8'h8B && u_sub.st == 8'h29);
        end
        if (out_v == 8'h82) begin
          fin_s10: assert final (out_v == 8'h82 && u_sub.st == 8'h29);
        end
      end
      initial begin
        #5;
        force u_sub.out_v[3:0] = 4'hB;
        force u_sub.st.lo = 4'h9;
        in_v <= 8'h82;
        $strobe("ST5 out=%0h st=%0h", out_v, u_sub.st);
        #5;
        release u_sub.out_v[3:0];
        release u_sub.st.lo;
        $strobe("ST10 out=%0h st=%0h", out_v, u_sub.st);
        #1;
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcome(*res, "fin_s5", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcome(*res, "fin_s10", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(res->stdout_text,
            "ST5 out=8b st=29\n"
            "ST10 out=82 st=29\n");
}

TEST(SvppM22SchedForceProgramTest, M4_R3_ForceSliceStructXmr_ParallelParity) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [3:0] hi;
      logic [3:0] lo;
    } pair_t;

    module sub(input logic [7:0] d, output wire [7:0] w);
      assign w = d;
      pair_t p = '{hi: 4'h4, lo: 4'h5};
    endmodule

    module top;
      logic [7:0] d = 8'h20;
      wire  [7:0] w, m0, m1;
      assign m0 = w + 8'h01;
      assign m1 = m0 + 8'h01;
      sub u_sub(.d(d), .w(w));
      initial begin
        #1;
        force u_sub.w[3:0] = 4'hC;
        force u_sub.p.lo = 4'hE;
        d = 8'h30;
        #1;
        $display("F w=%0h m1=%0h p=%0h", w, m1, u_sub.p);
        release u_sub.w[3:0];
        release u_sub.p.lo;
        #1;
        $display("R w=%0h m1=%0h p=%0h", w, m1, u_sub.p);
        $finish;
      end
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv,
                             "F w=3c m1=3e p=4e\n"
                             "R w=30 m1=32 p=4e\n");
}

// =============================================================================
// M5: clocking_1step_skews (`SV-14.4-CLOCKING-SKEWS-1STEP`)
// Minimal inline SV fixture specifically testing IEEE §14 clocking skew compliance.
// =============================================================================

TEST(SvppM22SchedForceProgramTest, M5_R0_Clocking1StepSkews_ActiveNba) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic [7:0] din = 8'h11;
      logic [7:0] din_sk = 8'h01;
      logic [7:0] dout = 8'h00;
      always #5 clk = ~clk;

      clocking cb @(posedge clk);
        default input #1step output #2;
        input din;
        input #2 din_sk;
        output dout;
      endclocking

      initial begin
        #3 din_sk = 8'h22;
        #1 din_sk = 8'h33;
        #2 din = 8'h99;
      end

      initial begin
        @(cb);
        cb.dout <= 8'hA5;
        #1;
        $display("T6 dout=%0h", dout);
        #1;
        $display("T7 din=%0h sk=%0h dout=%0h", cb.din, cb.din_sk, dout);
        cb.dout <= ##2 8'hEE;
        @(cb);
        @(cb);
        #1;
        $display("T26 dout=%0h", dout);
        #2;
        $display("T28 dout=%0h", dout);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "T6 dout=0\n"
            "T7 din=11 sk=22 dout=a5\n"
            "T26 dout=a5\n"
            "T28 dout=ee\n");
}

TEST(SvppM22SchedForceProgramTest, M5_R1_Clocking1StepSkews_ObservedReactive) {
  constexpr std::string_view kSv = R"sv(
    program tb_m5_r1(input logic clk);
      initial begin
        @(top.cb_prep);
        $display("RE t=%0t prep=%0h obs=%0h", $time, top.cb_prep.q, top.cb_obs.q);
        top.cb_prep.drv <= 8'h5A;
        #0;
        $display("RE_INACT t=%0t drv=%0h", $time, top.drv);
        @(top.cb_prep);
        $display("RE2 t=%0t prep=%0h obs=%0h drv=%0h",
                 $time, top.cb_prep.q, top.cb_obs.q, top.drv);
        $finish;
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] q = 8'h10;
      logic [7:0] drv = 8'h00;
      always #5 clk = ~clk;
      always_ff @(posedge clk) q <= q + 8'h10;

      clocking cb_prep @(posedge clk);
        default input #1step output #0;
        input q;
        output drv;
      endclocking

      clocking cb_obs @(posedge clk);
        default input #0 output #0;
        input q;
      endclocking

      tb_m5_r1 u_tb(.clk(clk));
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "RE t=5 prep=10 obs=20\n"
            "RE_INACT t=5 drv=0\n"
            "RE2 t=15 prep=20 obs=30 drv=5a\n");
}

TEST(SvppM22SchedForceProgramTest, M5_R2_Clocking1StepSkews_PreponedPostponed) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic [7:0] din = 8'h2A;
      logic [7:0] dout = 8'h00;
      always #5 clk = ~clk;

      clocking cb @(posedge clk);
        default input #1step output #0;
        input din;
        output dout;
      endclocking

      always_ff @(posedge clk) din <= 8'h7F;
      always_comb begin
        if (dout == 8'hC4) begin
          fin_cb: assert final (cb.din == 8'h2A && din == 8'h7F && dout == 8'hC4);
        end
      end

      initial begin
        @(cb);
        cb.dout <= 8'hC4;
        $strobe("POST t=%0t cb_din=%0h live_din=%0h dout=%0h", $time, cb.din, din, dout);
        #1;
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcome(*res, "fin_cb", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(res->stdout_text, "POST t=5 cb_din=2a live_din=7f dout=c4\n");
}

TEST(SvppM22SchedForceProgramTest, M5_R3_Clocking1StepSkews_ParallelParity) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic [7:0] x = 8'h05;
      logic [7:0] y0, y1, y2, dout = 8'h00;
      always #5 clk = ~clk;
      assign y0 = x + 8'h01;
      assign y1 = x + 8'h02;
      assign y2 = y0 + y1;

      clocking cb @(posedge clk);
        default input #1step output #2;
        input y2;
        output dout;
      endclocking

      always_ff @(posedge clk) x <= x + 8'h10;

      initial begin
        @(cb);
        cb.dout <= cb.y2;
        #3;
        $display("T8 samp=%0h dout=%0h live=%0h", cb.y2, dout, y2);
        @(cb);
        #3;
        $display("T18 samp=%0h dout=%0h live=%0h", cb.y2, dout, y2);
        $finish;
      end
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv,
                             "T8 samp=d dout=d live=2d\n"
                             "T18 samp=2d dout=d live=4d\n");
}

// =============================================================================
// M6: seq_triggered_endpoint (`SV-9.4.2-SEQ-TRIGGERED-EVT`)
// =============================================================================

TEST(SvppM22SchedForceProgramTest, M6_R0_SeqTriggeredEndpoint_ActiveNba) {
  constexpr std::string_view kSv = R"sv(
    module top;
      bit clk, a, b, c, ready;
      sequence seq;
        @(posedge clk) a ##1 b ##1 c;
      endsequence

      initial begin
        fork
          begin @(seq.triggered); $display("AT_TRIG t=%0t ready=%0d val=%0b", $time, ready, seq.triggered); end
          begin wait(seq.triggered); $display("WAIT_TRIG t=%0t ready=%0d val=%0b", $time, ready, seq.triggered); end
          begin
            a = 1;
            #2 clk = 1;
            #2 clk = 0; a = 0; b = 1;
            #2 clk = 1;
            #2 clk = 0; b = 0; c = 1;
            #2 clk = 1; ready <= 1; c <= 0;
            #2 clk = 0;
            $display("NEXT t=%0t val=%0b", $time, seq.triggered);
          end
        join
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("AT_TRIG t=10 ready=1 val=1\n"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("WAIT_TRIG t=10 ready=1 val=1\n"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("NEXT t=12 val=0\n"), std::string::npos) << res->stdout_text;
}

TEST(SvppM22SchedForceProgramTest, M6_R1_SeqTriggeredEndpoint_ObservedReactive) {
  constexpr std::string_view kSv = R"sv(
    program tb_m6_r1(output logic ack);
      initial begin
        ack = 1'b0;
        wait(top.s_req.triggered);
        $display("RE_WAIT t=%0t trig=%0b", $time, top.s_req.triggered);
        ack = 1'b1;
      end
    endprogram

    module top;
      bit clk, a, b;
      logic ack;
      sequence s_req;
        @(posedge clk) a ##1 b;
      endsequence

      tb_m6_r1 u_tb(.ack(ack));
      always @(posedge ack) $display("ACK_LOOPBACK t=%0t", $time);

      initial begin
        a = 1;
        #5 clk = 1;
        #5 clk = 0; a = 0; b = 1;
        #5 clk = 1;
        #5 clk = 0;
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "RE_WAIT t=15 trig=1\n"
            "ACK_LOOPBACK t=15\n");
}

TEST(SvppM22SchedForceProgramTest, M6_R2_SeqTriggeredEndpoint_PreponedPostponed) {
  constexpr std::string_view kSv = R"sv(
    module top;
      bit clk, a, b;
      sequence s_pp;
        @(posedge clk) a ##1 b;
      endsequence

      initial begin
        a = 1;
        #5 clk = 1; a = 0;  // Active mutation at t=5 must NOT clobber Preponed a==1!
        #5 clk = 0; b = 1;
        #5 clk = 1; b <= 0; // NBA mutation at t=15 must NOT clobber Preponed b==1!
        $strobe("ST15 t=%0t trig=%0b", $time, s_pp.triggered);
        #5 clk = 0;
        $strobe("ST20 t=%0t trig=%0b", $time, s_pp.triggered);
        #1;
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "ST15 t=15 trig=1\n"
            "ST20 t=20 trig=0\n");
}

TEST(SvppM22SchedForceProgramTest, M6_R3_SeqTriggeredEndpoint_ParallelParity) {
  constexpr std::string_view kSv = R"sv(
    module top;
      bit clk, a, b;
      logic [7:0] x = 8'h01, y0, y1;
      assign y0 = x + 8'h01;
      assign y1 = y0 + 8'h02;
      sequence s_par;
        @(posedge clk) a ##1 b;
      endsequence

      initial begin
        fork
          begin wait(s_par.triggered); $display("PAR_W t=%0t y1=%0h trig=%0b", $time, y1, s_par.triggered); end
          begin
            a = 1; x = 8'h10;
            #5 clk = 1;
            #5 clk = 0; a = 0; b = 1; x = 8'h20;
            #5 clk = 1;
            #5 clk = 0;
          end
        join
        $finish;
      end
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv, "PAR_W t=15 y1=23 trig=1\n");
}

// =============================================================================
// M7: wait_order_cross_region (`SV-15.5.4-WAIT-ORDER-REACTIVE`)
// =============================================================================

TEST(SvppM22SchedForceProgramTest, M7_R0_WaitOrderCrossRegion_ActiveNba) {
  constexpr std::string_view kSv = R"sv(
    module top;
      event e1, e2, e3;
      initial begin
        // 1. Same-timestep Active -> Inactive -> NBA in-order!
        fork
          begin
            wait_order(e1, e2, e3) $display("WO_SAME_PASS t=%0t", $time);
            else $display("WO_SAME_FAIL");
          end
          begin
            #2;
            ->e1;
            ->>e3;
            #0;
            ->e2;
          end
        join

        // 2. First event already triggered at current timestep!
        #5;
        ->e1;
        fork
          begin
            wait_order(e1, e2) $display("WO_PRE_PASS t=%0t", $time);
            else $display("WO_PRE_FAIL");
          end
          begin
            #3;
            ->e2;
          end
        join

        // 3. Out-of-order immediate failure invokes `else`!
        fork
          begin
            wait_order(e1, e2, e3) $display("WO_OOO_PASS");
            else $display("WO_OOO_FAIL t=%0t", $time);
          end
          begin
            #2; ->e1;
            #2; ->e3;
            #2; ->e2;
          end
        join

        // 4. Out-of-order without `else` reports runtime error cleanly!
        fork
          begin
            wait_order(e1, e2);
          end
          begin
            #2; ->e2;
          end
        join
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->error_count, 1u);
  EXPECT_NE(res->stdout_text.find("WO_SAME_PASS t=2\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("WO_PRE_PASS t=10\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("WO_OOO_FAIL t=14\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("wait_order events triggered out of order"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppM22SchedForceProgramTest, M7_R1_WaitOrderCrossRegion_ObservedReactive) {
  constexpr std::string_view kSv = R"sv(
    program tb_m7_r1(input logic clk);
      initial begin
        fork
          begin
            wait_order(top.e_act, top.e_nba, top.e_obs, top.e_re)
              $display("RE_WO_PASS t=%0t", $time);
            else
              $display("RE_WO_FAIL");
          end
          begin
            @(posedge clk);
            ->top.e_re;
          end
        join
        $finish;
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic arm = 1'b1;
      event e_act, e_nba, e_obs, e_re;
      always #5 clk = ~clk;

      p_obs_trig: assert property (@(posedge clk) arm) ->e_obs;

      tb_m7_r1 u_tb(.clk(clk));

      initial begin
        @(posedge clk);
        ->e_act;
        ->>e_nba;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "RE_WO_PASS t=5\n");
}

TEST(SvppM22SchedForceProgramTest, M7_R2_WaitOrderCrossRegion_PreponedPostponed) {
  constexpr std::string_view kSv = R"sv(
    module top;
      event e1, e2;
      int status = 0;
      always_comb begin
        if (status == 1) begin
          fin_wo1: assert final (status == 1);
        end
        if (status == 4) begin
          fin_wo2: assert final (status == 4);
        end
      end
      initial begin
        fork
          begin
            wait_order(e1, e2) status = 1;
            else status = 2;
          end
          begin
            #5;
            $strobe("ST5 status=%0d", status);
            ->e1;
            ->>e2;
            #5;
          end
        join
        fork
          begin
            wait_order(e1, e2) status = 3;
            else status = 4;
          end
          begin
            #2;
            $strobe("ST12 status=%0d", status);
            ->e2;
            #2;
          end
        join
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(CountOutcome(*res, "fin_wo1", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(CountOutcome(*res, "fin_wo2", AssertionOutcome::kPass), 1u);
  EXPECT_EQ(res->stdout_text,
            "ST5 status=1\n"
            "ST12 status=4\n");
}

TEST(SvppM22SchedForceProgramTest, M7_R3_WaitOrderCrossRegion_ParallelParity) {
  constexpr std::string_view kSv = R"sv(
    program tb_m7_r3(input logic clk);
      initial begin
        fork
          begin
            wait_order(top.e1, top.e2, top.e3)
              $display("PAR_WO_PASS t=%0t sum=%0d", $time, top.sum);
            else
              $display("PAR_WO_FAIL");
          end
          begin
            @(posedge clk);
            ->top.e3;
          end
        join
        $finish;
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic [7:0] a = 8'd4, b = 8'd6, c0, c1, sum;
      event e1, e2, e3;
      always #5 clk = ~clk;
      assign c0 = a + 8'd1;
      assign c1 = b + 8'd2;
      assign sum = c0 + c1;
      tb_m7_r3 u_tb(.clk(clk));
      initial begin
        @(posedge clk);
        ->e1;
        ->>e2;
      end
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv, "PAR_WO_PASS t=5 sum=13\n");
}

TEST(SvppM22SchedForceProgramTest, M5_ClockingIffEventGating) {
  static constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic en = 1'b0;
      logic [7:0] d = 8'h11;
      int wakes = 0;
      always #5 clk = ~clk;

      clocking cb @(posedge clk iff en);
        default input #1step;
        input d;
      endclocking

      initial begin
        // t=5: posedge clk with en==0 -> gated out!
        #7;
        d = 8'h22;
        en = 1'b1;
        // t=15: posedge clk with en==1 -> fires & samples d==8'h22!
        #10;
        en = 1'b0;
        d = 8'h33;
        // t=25: posedge clk with en==0 -> gated out!
        #10;
        en = 1'b1;
        d = 8'h44;
        // t=35: posedge clk with en==1 -> fires & samples d==8'h44!
        #12;
        $display("IFF_DONE wakes=%0d", wakes);
        $finish;
      end

      initial begin
        forever begin
          @(cb);
          wakes = wakes + 1;
          $display("CB_WAKE t=%0t d=%0h", $time, cb.d);
        end
      end
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv, "CB_WAKE t=15 d=22\nCB_WAKE t=35 d=44\nIFF_DONE wakes=2\n");
}

}  // namespace
