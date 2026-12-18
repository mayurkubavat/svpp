// =============================================================================
// svpp_gls_notifier_timing_test.cpp — GLS Timing Check Notifier X-Injection &
// IEEE 1800-2023 §31.9 Negative Timing Limit Delayed Signals Test Suite
// =============================================================================
//
// Covers:
//   - GLS-31.4-NOTIFIER-X-INJECT (`notifier_x_propagation`): all 10 IEEE §31
//     timing checks, notifier register toggling, sequential UDP `*`/`?` X
//     injection, and downstream X propagation across all 4 cell classes.
//   - GLS-31.9-NEG-TCHK-DELAYED (`neg_setuphold_delayed_sig` &
//     `neg_recrem_async_reset`): negative setup/hold and negative recovery/
//     removal delayed signals preserving sampling order across all 4 cell
//     classes, plus infeasible negative-limit conflict diagnostics.
// =============================================================================

#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

#include "svpp/frontend/gls_sdf.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

struct GlsRunOut {
  svpp::sim::RunResult res;
  svpp::sim::GlsTimingStats stats;
  std::vector<svpp::sim::TimingViolationEvent> violations;
  std::vector<svpp::ir::SdfDiagnostic> diagnostics;
  svpp::ir::SimDesign design;
};

GlsRunOut RunGls(std::string_view src, svpp::sim::SimOptions opts = {},
                 std::string_view sdf_inline = {},
                 svpp::ScopeId sdf_scope = svpp::ScopeId::Invalid()) {
  auto design = svpp::frontend::CompileString("gls_notifier_test.sv", std::string(src));
  EXPECT_TRUE(design.has_value()) << (design.has_value() ? "" : design.error().Format());
  if (!design.has_value()) {
    return {};
  }
  if (!opts.max_time.has_value()) {
    opts.max_time = 100'000;
  }
  svpp::sim::Kernel kernel(*design, std::move(opts));
  if (!sdf_inline.empty()) {
    auto st = kernel.AnnotateSdfString(sdf_inline, "inline.sdf", sdf_scope);
    EXPECT_TRUE(st.has_value()) << (st.has_value() ? "" : st.error().Format());
  }
  auto r = kernel.Run();
  EXPECT_TRUE(r.has_value()) << (r.has_value() ? "" : r.error().Format());
  if (!r.has_value()) {
    return {};
  }
  return GlsRunOut{
      .res = std::move(*r),
      .stats = kernel.GlsStats(),
      .violations = kernel.GlsTimingViolations(),
      .diagnostics = kernel.GlsDiagnostics(),
      .design = std::move(*design),
  };
}

// =============================================================================
// Feature 1: notifier_x_propagation (GLS-31.4-NOTIFIER-X-INJECT) x 4 Cell Classes
// =============================================================================

TEST(SvppGlsNotifierTimingTest, CombIopathInterconnectNotifierXPropagation) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
primitive comb_mux_udp (y, en, a, notif);
  output y;
  input en, a, notif;
  table
    // en a notif : y
       0  ?   ?   : 0;
       1  0   0   : 0;
       1  1   0   : 1;
       1  0   1   : x;
       1  1   1   : x;
  endtable
endprimitive

module comb_gated_cell (input wire en, input wire a, output wire y);
  reg notifier = 1'b0;
  wire y_int;
  comb_mux_udp u0 (y_int, en, a, notifier);
  buf u1 (y, y_int);
  specify
    (a => y) = (2, 2);
    $width(posedge en, 5, 0, notifier);
  endspecify
endmodule

module inv_stage (input wire a, output wire y);
  not u0 (y, a);
  specify
    (a => y) = (2, 2);
  endspecify
endmodule

module top;
  logic en = 1'b0;
  logic a = 1'b1;
  wire mid, out_y;
  comb_gated_cell u_comb (.en(en), .a(a), .y(mid));
  inv_stage u_inv (.a(mid), .y(out_y));

  initial begin
    #10;
    // Clean wide enable pulse (width=8 >= 5): no violation, out_y = ~1 = 0.
    en = 1'b1;
    #8;
    $display("CLEAN mid=%b out=%b", mid, out_y);
    en = 1'b0;
    #10;
    // Narrow enable glitch (width=2 < 5): triggers $width notifier -> X propagates to out_y!
    en = 1'b1;
    #2;
    en = 1'b0;
    #1;
    en = 1'b1;
    #6;
    $display("VIOL mid=%b out=%b", mid, out_y);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("CLEAN mid=1 out=0"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("VIOL mid=x out=x"), std::string::npos) << out.res.stdout_text;
  EXPECT_GE(out.stats.timing_violations, 1u);
  EXPECT_GE(out.stats.notifier_toggles, 1u);
}

TEST(SvppGlsNotifierTimingTest, SeqFlopUdpNotifierXPropagation) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
primitive dff_rst_udp (q, clk, d, rst_n, notifier);
  output q;
  reg q;
  input clk, d, rst_n, notifier;
  initial q = 1'b0;
  table
    // clk  d  rst_n  notif : q : q_next
       ?    ?    0      ?   : ? : 0;
       (01) 0    1      ?   : ? : 0;
       (01) 1    1      ?   : ? : 1;
       (?0) ?    1      ?   : ? : -;
       ?   (??)  1      ?   : ? : -;
       ?    ?   (01)    ?   : ? : -;
       ?    ?    1      *   : ? : x;
  endtable
endprimitive

module seq_dff_cell (input wire clk, input wire d, input wire rst_n, output wire q);
  reg notifier = 1'b0;
  wire q_int;
  dff_rst_udp u0 (q_int, clk, d, rst_n, notifier);
  buf u1 (q, q_int);
  specify
    (posedge clk => (q +: d)) = (2, 2);
    (negedge rst_n => (q +: 1'b0)) = (2, 2);
    $setuphold(posedge clk &&& rst_n, d, 4, 3, notifier);
  endspecify
endmodule

module top;
  logic clk = 1'b0;
  logic d = 1'b0;
  logic rst_n = 1'b0;
  wire q1, q1_inv, q2;

  seq_dff_cell u_ff1 (.clk(clk), .d(d), .rst_n(rst_n), .q(q1));
  assign q1_inv = ~q1;
  seq_dff_cell u_ff2 (.clk(clk), .d(q1_inv), .rst_n(rst_n), .q(q2));

  initial begin
    #5 rst_n = 1'b1;
    // Cycle 1: clean setup (t_d=10, t_clk=20 -> margin=10 >= 4).
    #5 d = 1'b1;
    #10 clk = 1'b1;
    #5;
    $display("C1 q1=%b q1_inv=%b", q1, q1_inv);
    clk = 1'b0;
    #13;
    // Cycle 2: setup violation on u_ff1 (t_d=38, t_clk=40 -> margin=2 < 4).
    d = 1'b0;
    #2 clk = 1'b1;
    #5;
    $display("SETUP_VIOL q1=%b q1_inv=%b", q1, q1_inv);
    clk = 1'b0;
    #15;
    // Cycle 3: X on q1_inv propagates into u_ff2 on next clean clock!
    clk = 1'b1;
    #5;
    $display("PROP_Q2 q1=%b q2=%b", q1, q2);
    clk = 1'b0;
    // Cycle 4: clean capture recovers q1 to 1, then hold violation (t_d=t_clk+1 < 3) re-injects X.
    #10 d = 1'b1;
    #10 clk = 1'b1;
    #5;
    $display("RECOVER q1=%b", q1);
    clk = 1'b0;
    #10 clk = 1'b1;
    #1 d = 1'b0;
    #5;
    $display("HOLD_VIOL q1=%b", q1);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("C1 q1=1 q1_inv=0"), std::string::npos) << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("SETUP_VIOL q1=x q1_inv=x"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("PROP_Q2 q1=0 q2=x"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("RECOVER q1=1"), std::string::npos) << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("HOLD_VIOL q1=x"), std::string::npos) << out.res.stdout_text;
  EXPECT_GE(out.stats.timing_violations, 2u);
  EXPECT_GE(out.stats.notifier_toggles, 2u);
}

TEST(SvppGlsNotifierTimingTest, Cdc2ffSyncNotifierXPropagation) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
primitive sync_dff_udp (q, clk, d, rst_n, notif);
  output q;
  reg q;
  input clk, d, rst_n, notif;
  initial q = 1'b0;
  table
    ?    ?    0    ? : ? : 0;
    (01) 0    1    ? : ? : 0;
    (01) 1    1    ? : ? : 1;
    (?0) ?    1    ? : ? : -;
    ?   (??)  1    ? : ? : -;
    ?    ?   (01)  ? : ? : -;
    ?    ?    1    * : ? : x;
  endtable
endprimitive

module sync_flop (input wire clk, input wire d, input wire rst_n, output wire q);
  reg notif = 1'b0;
  wire q_int;
  sync_dff_udp u0 (q_int, clk, d, rst_n, notif);
  buf u1 (q, q_int);
  specify
    (posedge clk => (q +: d)) = (1, 1);
    $setuphold(posedge clk &&& rst_n, d, 3, 2, notif);
  endspecify
endmodule

module cdc_2ff (input wire dst_clk, input wire rst_n, input wire async_d, output wire sync_q);
  wire stage1_q;
  sync_flop u_sync_ff1 (.clk(dst_clk), .d(async_d), .rst_n(rst_n), .q(stage1_q));
  sync_flop u_sync_ff2 (.clk(dst_clk), .d(stage1_q), .rst_n(rst_n), .q(sync_q));
endmodule

module top;
  logic dst_clk = 1'b0;
  logic rst_n = 1'b1;
  logic async_d = 1'b0;
  wire sync_q;
  cdc_2ff u_cdc (.dst_clk(dst_clk), .rst_n(rst_n), .async_d(async_d), .sync_q(sync_q));

  initial begin
    // Async crossing violates stage1 setup (t_d=19, t_clk=20 -> margin=1 < 3) with NO waiver.
    #19 async_d = 1'b1;
    #1 dst_clk = 1'b1;
    #5 dst_clk = 1'b0;
    #5 dst_clk = 1'b1;
    #5;
    $display("UNWAIVED_CDC sync_q=%b", sync_q);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("UNWAIVED_CDC sync_q=x"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_GE(out.stats.notifier_toggles, 1u);
}

TEST(SvppGlsNotifierTimingTest, SramMacroWrapperNotifierXPropagation) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module sram_macro (
  input wire clk,
  input wire ce_n,
  input wire we_n,
  input wire [3:0] addr,
  input wire [7:0] wdata,
  output reg [7:0] rdata
);
  reg [7:0] mem [0:15];
  reg notifier = 1'b0;

  initial rdata = 8'h00;

  always @(posedge clk) begin
    if (!ce_n) begin
      if (!we_n) begin
        mem[addr] <= wdata;
      end else begin
        rdata <= mem[addr];
      end
    end
  end

  always @(notifier) begin
    rdata <= 8'hxx;
  end

  specify
    (posedge clk => (rdata +: wdata)) = (2, 2);
    $setuphold(posedge clk &&& (~ce_n), wdata, 4, 2, notifier);
    $width(posedge clk, 5, 0, notifier);
    $period(posedge clk, 10, notifier);
  endspecify
endmodule

module top;
  logic clk = 1'b0;
  logic ce_n = 1'b0;
  logic we_n = 1'b0;
  logic [3:0] addr = 4'h3;
  logic [7:0] wdata = 8'hA5;
  wire [7:0] rdata;

  sram_macro u_sram (.clk(clk), .ce_n(ce_n), .we_n(we_n), .addr(addr), .wdata(wdata),
                     .rdata(rdata));

  initial begin
    // Clean write at t=20 (setup=20 >= 4, pulse width=6 >= 5).
    #20 clk = 1'b1;
    #6 clk = 1'b0;
    // Clean read at t=36 (period=16 >= 10).
    #4 we_n = 1'b1;
    #6 clk = 1'b1;
    #6 clk = 1'b0;
    $display("SRAM_CLEAN rdata=%h", rdata);
    // Period violation at t=44 (period = 44 - 36 = 8 < 10) -> notifier corrupts rdata to xx!
    #2 clk = 1'b1;
    #5 clk = 1'b0;
    $display("SRAM_PERIOD_VIOL rdata=%h", rdata);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("SRAM_CLEAN rdata=a5"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("SRAM_PERIOD_VIOL rdata=xx"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_GE(out.stats.timing_violations, 1u);
  EXPECT_GE(out.stats.notifier_toggles, 1u);
}

TEST(SvppGlsNotifierTimingTest, AllTenIeeeTimingChecksNotifierToggle) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module all_tchk_cell (
  input wire clk,
  input wire d_su,
  input wire d_hd,
  input wire d_sh,
  input wire rst_rec,
  input wire rst_rem,
  input wire rst_rr,
  input wire skew_b,
  input wire nc_data
);
  reg n_su = 0, n_hd = 0, n_sh = 0, n_rec = 0, n_rem = 0;
  reg n_rr = 0, n_wid = 0, n_per = 0, n_skew = 0, n_nc = 0;
  specify
    $setup(d_su, posedge clk, 4, n_su);
    $hold(posedge clk, d_hd, 4, n_hd);
    $setuphold(posedge clk, d_sh, 4, 4, n_sh);
    $recovery(posedge rst_rec, posedge clk, 4, n_rec);
    $removal(posedge rst_rem, posedge clk, 4, n_rem);
    $recrem(posedge rst_rr, posedge clk, 4, 4, n_rr);
    $width(posedge clk, 5, 0, n_wid);
    $period(posedge clk, 12, n_per);
    $skew(posedge clk, posedge skew_b, 3, n_skew);
    $nochange(posedge clk, nc_data, 0, 0, n_nc);
  endspecify
endmodule

module top;
  logic clk = 0, d_su = 0, d_hd = 0, d_sh = 0;
  logic rst_rec = 0, rst_rem = 0, rst_rr = 0, skew_b = 0, nc_data = 0;

  all_tchk_cell u0 (
    .clk(clk), .d_su(d_su), .d_hd(d_hd), .d_sh(d_sh),
    .rst_rec(rst_rec), .rst_rem(rst_rem), .rst_rr(rst_rr),
    .skew_b(skew_b), .nc_data(nc_data)
  );

  initial begin
    #18;
    d_su = 1;       // t=18 -> setup viol on clk@20 (diff=2 < 4)
    d_sh = 1;       // t=18 -> setuphold viol on clk@20
    rst_rec = 1;    // t=18 -> recovery viol on clk@20 (diff=2 < 4)
    rst_rr = 1;     // t=18 -> recrem recovery viol on clk@20
    #2 clk = 1;     // t=20: posedge clk
    #1 d_hd = 1;    // t=21 -> hold viol (diff=1 < 4)
    nc_data = 1;    // t=21 -> nochange viol while clk high
    rst_rem = 1;    // t=21 -> removal viol (diff=1 < 4)
    #2 clk = 0;     // t=23 -> width viol (width=3 < 5)
    #2 skew_b = 1;  // t=25 -> skew viol (diff=5 > 3)
    #3 clk = 1;     // t=28 -> period viol (period=8 < 12)
    #10;
    $display("NOTIFS=%b%b%b%b%b%b%b%b%b%b",
             u0.n_su, u0.n_hd, u0.n_sh, u0.n_rec, u0.n_rem,
             u0.n_rr, u0.n_wid, u0.n_per, u0.n_skew, u0.n_nc);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("NOTIFS=1111111111"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_GE(out.stats.notifier_toggles, 10u);
}

// =============================================================================
// Feature 2: neg_setuphold_delayed_sig (GLS-31.9-NEG-TCHK-DELAYED) x 4 Cell Classes
// =============================================================================

TEST(SvppGlsNotifierTimingTest, SeqFlopUdpNegSetupHoldDelayed) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
primitive dff_neg_udp (q, clk, d, notif);
  output q;
  reg q;
  input clk, d, notif;
  initial q = 1'b0;
  table
    (01) 0 ? : ? : 0;
    (01) 1 ? : ? : 1;
    (?0) ? ? : ? : -;
    ? (??) ? : ? : -;
    ?  ?   * : ? : x;
  endtable
endprimitive

module dff_neg_setup (input wire clk, input wire d, output wire q);
  reg notif = 1'b0;
  wire d_clk, d_d, q_int;
  dff_neg_udp u0 (q_int, d_clk, d_d, notif);
  buf u1 (q, q_int);
  specify
    (posedge clk => (q +: d)) = (1, 1);
    $setuphold(posedge clk, d, -2, 6, notif, , , d_clk, d_d);
  endspecify
endmodule

module dff_neg_hold (input wire clk, input wire d, output wire q);
  reg notif = 1'b0;
  wire d_clk, d_d, q_int;
  dff_neg_udp u0 (q_int, d_clk, d_d, notif);
  buf u1 (q, q_int);
  specify
    (posedge clk => (q +: d)) = (1, 1);
    $setuphold(posedge clk, d, 6, -2, notif, , , d_clk, d_d);
  endspecify
endmodule

module top;
  logic clk_ns = 0, d_ns = 0;
  logic clk_nh = 0, d_nh = 0;
  wire q_ns, q_nh;

  dff_neg_setup u_ns (.clk(clk_ns), .d(d_ns), .q(q_ns));
  dff_neg_hold  u_nh (.clk(clk_nh), .d(d_nh), .q(q_nh));

  initial begin
    // 1. Negative setup (-2, +6): forbidden window is (t_clk+2, t_clk+6).
    //    d changes at t_clk+1 (t=21): LEGAL! delayed_clk arrives at t=22 so q_ns captures 1!
    #20 clk_ns = 1'b1;
    #1  d_ns = 1'b1;
    #6;
    $display("NEG_SETUP_LEGAL q_ns=%b", q_ns);
    clk_ns = 1'b0;

    //    Now violate: clk at t=40, d changes at t=43 (inside (42, 46)) -> VIOLATION -> q_ns = x!
    #13 clk_ns = 1'b1;
    #3  d_ns = 1'b0;
    #6;
    $display("NEG_SETUP_VIOL q_ns=%b", q_ns);
    clk_ns = 1'b0;

    // 2. Negative hold (+6, -2): forbidden window is (t_clk-6, t_clk-2).
    //    d changes at t=69 (1ns BEFORE clk at t=70): LEGAL! delayed_d shifts to t=71,
    //    so clk@70 cleanly captures OLD value 0 with ZERO violation!
    #20 d_nh = 1'b1;  // t=69
    #1  clk_nh = 1'b1;  // t=70
    #6;
    $display("NEG_HOLD_LEGAL q_nh=%b", q_nh);
    clk_nh = 1'b0;

    //    Now violate: d changes at t=86 (inside (84, 88) for clk@90) -> VIOLATION -> q_nh = x!
    #10 d_nh = 1'b0;  // t=86
    #4  clk_nh = 1'b1;  // t=90
    #6;
    $display("NEG_HOLD_VIOL q_nh=%b", q_nh);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("NEG_SETUP_LEGAL q_ns=1"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("NEG_SETUP_VIOL q_ns=x"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("NEG_HOLD_LEGAL q_nh=0"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("NEG_HOLD_VIOL q_nh=x"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_EQ(out.stats.timing_violations, 2u);
}

TEST(SvppGlsNotifierTimingTest, CombIopathInterconnectNegSetupHoldDelayed) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module buf_cell (input wire a, output wire y);
  buf u0 (y, a);
  specify
    (a => y) = (2, 2);
  endspecify
endmodule

module neg_capture_cell (input wire clk, input wire d, output reg q);
  reg notif = 1'b0;
  wire d_clk, d_d;
  initial q = 1'b0;
  always @(posedge d_clk) q <= d_d;
  always @(notif) q <= 1'bx;
  specify
    (posedge clk => (q +: d)) = (1, 1);
    $setuphold(posedge clk, d, -2, 6, notif, , , d_clk, d_d);
  endspecify
endmodule

module top;
  logic clk_in = 0, d_in = 0;
  wire clk_buf, d_buf, q;
  buf_cell u_cbuf (.a(clk_in), .y(clk_buf));
  buf_cell u_dbuf (.a(d_in), .y(d_buf));
  neg_capture_cell u_cap (.clk(clk_buf), .d(d_buf), .q(q));

  initial begin
    // Through equal 2ns comb buffers: clk_buf@22, d_buf@23 (margin = +1 after clk, legal for -2).
    #20 clk_in = 1'b1;
    #1  d_in = 1'b1;
    #10;
    $display("COMB_NEG_LEGAL q=%b", q);
    clk_in = 1'b0;
    // Violate: clk_in@40 (clk_buf@42), d_in@43 (d_buf@45 inside (44, 48)).
    #9  clk_in = 1'b1;
    #3  d_in = 1'b0;
    #10;
    $display("COMB_NEG_VIOL q=%b", q);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("COMB_NEG_LEGAL q=1"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("COMB_NEG_VIOL q=x"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_EQ(out.stats.timing_violations, 1u);
}

TEST(SvppGlsNotifierTimingTest, Cdc2ffSyncNegSetupHoldDelayed) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
primitive cdc_neg_udp (q, clk, d, notif);
  output q;
  reg q;
  input clk, d, notif;
  initial q = 1'b0;
  table
    (01) 0 ? : ? : 0;
    (01) 1 ? : ? : 1;
    (?0) ? ? : ? : -;
    ? (??) ? : ? : -;
    ?  ?   * : ? : x;
  endtable
endprimitive

module cdc_neg_ff (input wire clk, input wire d, output wire q);
  reg notif = 1'b0;
  wire d_clk, d_d, q_int;
  cdc_neg_udp u0 (q_int, d_clk, d_d, notif);
  buf u1 (q, q_int);
  specify
    (posedge clk => (q +: d)) = (5, 5);
    $setuphold(posedge clk, d, -2, 6, notif, , , d_clk, d_d);
  endspecify
endmodule

module top;
  logic clk = 0, async_d = 0;
  wire q1, q2;
  cdc_neg_ff u_sync_ff1 (.clk(clk), .d(async_d), .q(q1));
  cdc_neg_ff u_sync_ff2 (.clk(clk), .d(q1), .q(q2));

  initial begin
    // Legal negative-setup margin on stage1 (async_d@21 for clk@20 -> q1=1 cleanly).
    #20 clk = 1'b1;
    #1  async_d = 1'b1;
    #9  clk = 1'b0;
    // Stage 2 cleanly captures q1=1 on next edge at t=40.
    #10 clk = 1'b1;
    #8;
    $display("CDC_NEG_LEGAL q1=%b q2=%b", q1, q2);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("CDC_NEG_LEGAL q1=1 q2=1"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_EQ(out.stats.timing_violations, 0u);
}

TEST(SvppGlsNotifierTimingTest, SramMacroWrapperNegSetupHoldDelayed) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module sram_neg_macro (
  input wire clk,
  input wire we_n,
  input wire [7:0] wdata,
  output reg [7:0] rdata
);
  reg [7:0] slot = 8'h00;
  reg notif = 1'b0;
  wire d_clk;
  wire [7:0] d_wdata;
  initial rdata = 8'h00;
  always @(posedge d_clk) begin
    if (!we_n) slot <= d_wdata;
    else rdata <= slot;
  end
  always @(notif) rdata <= 8'hxx;
  specify
    (posedge clk => (rdata +: wdata)) = (1, 1);
    $setuphold(posedge clk, wdata, -2, 6, notif, , , d_clk, d_wdata);
  endspecify
endmodule

module top;
  logic clk = 0, we_n = 0;
  logic [7:0] wdata = 8'h00;
  wire [7:0] rdata;
  sram_neg_macro u_sram (.clk(clk), .we_n(we_n), .wdata(wdata), .rdata(rdata));

  initial begin
    // Legal negative-setup write: clk@20, wdata=8'h5C at t=21 -> d_clk@22 captures 5C!
    #20 clk = 1'b1;
    #1  wdata = 8'h5C;
    #9  clk = 1'b0;
    #5  we_n = 1'b1;
    #5  clk = 1'b1;
    #6;
    $display("SRAM_NEG_LEGAL rdata=%h", rdata);
    clk = 1'b0;
    // Violate negative-setup window: clk@60, wdata changes at t=63 (in (62, 66)).
    #14 clk = 1'b1;
    #3  wdata = 8'h99;
    #6;
    $display("SRAM_NEG_VIOL rdata=%h", rdata);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("SRAM_NEG_LEGAL rdata=5c"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("SRAM_NEG_VIOL rdata=xx"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_EQ(out.stats.timing_violations, 1u);
}

// =============================================================================
// Feature 3: neg_recrem_async_reset (GLS-31.9-NEG-TCHK-DELAYED) x 4 Cell Classes
// =============================================================================

TEST(SvppGlsNotifierTimingTest, SeqFlopUdpNegRecRemAsyncReset) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
primitive dff_rr_udp (q, clk, d, rst_n, notif);
  output q;
  reg q;
  input clk, d, rst_n, notif;
  initial q = 1'b0;
  table
    ?    ?    0    ? : ? : 0;
    (01) 0    1    ? : ? : 0;
    (01) 1    1    ? : ? : 1;
    (?0) ?    1    ? : ? : -;
    ?   (??)  1    ? : ? : -;
    ?    ?   (01)  ? : ? : -;
    ?    ?    1    * : ? : x;
  endtable
endprimitive

module dff_neg_rem (input wire clk, input wire d, input wire rst_n, output wire q);
  reg notif = 1'b0;
  wire d_rst, d_clk, q_int;
  dff_rr_udp u0 (q_int, d_clk, d, d_rst, notif);
  buf u1 (q, q_int);
  specify
    (posedge clk => (q +: d)) = (1, 1);
    $recrem(posedge rst_n, posedge clk, 6, -2, notif, , , d_rst, d_clk);
  endspecify
endmodule

module dff_neg_rec (input wire clk, input wire d, input wire rst_n, output wire q);
  reg notif = 1'b0;
  wire d_rst, d_clk, q_int;
  dff_rr_udp u0 (q_int, d_clk, d, d_rst, notif);
  buf u1 (q, q_int);
  specify
    (posedge clk => (q +: d)) = (1, 1);
    $recrem(posedge rst_n, posedge clk, -2, 6, notif, , , d_rst, d_clk);
  endspecify
endmodule

module top;
  logic clk1 = 0, d1 = 1, rst1 = 0;
  logic clk2 = 0, d2 = 1, rst2 = 0;
  wire q1, q2;

  dff_neg_rem u_nrem (.clk(clk1), .d(d1), .rst_n(rst1), .q(q1));
  dff_neg_rec u_nrec (.clk(clk2), .d(d2), .rst_n(rst2), .q(q2));

  initial begin
    // 1. Negative removal (rec=+6, rem=-2): forbidden clk window around rst_n@20 is (22, 26).
    //    clk@21 is LEGAL; d_rst releases at t=22 so reset still holds q1=0 cleanly!
    #20 rst1 = 1'b1;
    #1  clk1 = 1'b1;
    #6;
    $display("NEG_REM_LEGAL q1=%b", q1);
    clk1 = 1'b0; rst1 = 1'b0;
    //    Now violate: rst1@40, clk1@43 (in (42, 46)) -> VIOLATION -> q1=x!
    #13 rst1 = 1'b1;
    #3  clk1 = 1'b1;
    #6;
    $display("NEG_REM_VIOL q1=%b", q1);
    clk1 = 1'b0;

    // 2. Negative recovery (rec=-2, rem=+6): forbidden clk window around rst_n@70 is (64, 68).
    //    clk@69 (1ns BEFORE rst2@70) is LEGAL; d_clk shifts to t=71 (after rst2=1) -> q2=1!
    #20 clk2 = 1'b1;  // t=69
    #1  rst2 = 1'b1;  // t=70
    #6;
    $display("NEG_REC_LEGAL q2=%b", q2);
    clk2 = 1'b0; rst2 = 1'b0;
    //    Now violate: clk2@86 (in (84, 88)) before rst2@90 -> VIOLATION -> q2=x!
    #10 clk2 = 1'b1;  // t=86
    #4  rst2 = 1'b1;  // t=90
    #6;
    $display("NEG_REC_VIOL q2=%b", q2);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("NEG_REM_LEGAL q1=0"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("NEG_REM_VIOL q1=x"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("NEG_REC_LEGAL q2=1"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("NEG_REC_VIOL q2=x"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_EQ(out.stats.timing_violations, 2u);
}

TEST(SvppGlsNotifierTimingTest, CombIopathInterconnectNegRecRemReset) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module rst_buf_cell (input wire a, output wire y);
  buf u0 (y, a);
  specify
    (a => y) = (2, 2);
  endspecify
endmodule

module rst_flop_neg_rem (input wire clk, input wire d, input wire rst_n, output reg q);
  reg notif = 1'b0;
  wire d_rst, d_clk;
  initial q = 1'b0;
  always @(posedge d_clk or negedge d_rst) begin
    if (!d_rst) q <= 1'b0;
    else q <= d;
  end
  always @(notif) q <= 1'bx;
  specify
    $recrem(posedge rst_n, posedge clk, 6, -2, notif, , , d_rst, d_clk);
  endspecify
endmodule

module top;
  logic rst_raw = 0, clk = 0, d = 1;
  wire rst_buf, q;
  rst_buf_cell u_rbuf (.a(rst_raw), .y(rst_buf));
  rst_flop_neg_rem u_ff (.clk(clk), .d(d), .rst_n(rst_buf), .q(q));

  initial begin
    // rst_raw@18 -> rst_buf@20 -> d_rst@22. clk@21 is LEGAL (not in (22, 26)) and holds q=0!
    #18 rst_raw = 1'b1;
    #3  clk = 1'b1;  // t=21
    #6;
    $display("COMB_RR_LEGAL q=%b", q);
    clk = 1'b0; rst_raw = 1'b0;
    // Violate: rst_raw@38 -> rst_buf@40, clk@43 (in (42, 46)) -> q=x!
    #11 rst_raw = 1'b1;  // t=38
    #5  clk = 1'b1;      // t=43
    #6;
    $display("COMB_RR_VIOL q=%b", q);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("COMB_RR_LEGAL q=0"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("COMB_RR_VIOL q=x"), std::string::npos) << out.res.stdout_text;
  EXPECT_EQ(out.stats.timing_violations, 1u);
}

TEST(SvppGlsNotifierTimingTest, Cdc2ffSyncNegRecRemAsyncReset) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module cdc_rr_ff (input wire clk, input wire d, input wire rst_n, output reg q);
  reg notif = 1'b0;
  wire d_rst, d_clk;
  initial q = 1'b0;
  always @(posedge d_clk or negedge d_rst) begin
    if (!d_rst) q <= 1'b0;
    else q <= d;
  end
  always @(notif) q <= 1'bx;
  specify
    $recrem(posedge rst_n, posedge clk, 6, -2, notif, , , d_rst, d_clk);
  endspecify
endmodule

module top;
  logic clk = 0, rst_n = 0, async_d = 1;
  wire q1, q2;
  cdc_rr_ff u_sync_ff1 (.clk(clk), .d(async_d), .rst_n(rst_n), .q(q1));
  cdc_rr_ff u_sync_ff2 (.clk(clk), .d(q1), .rst_n(rst_n), .q(q2));

  initial begin
    // Release rst_n@20, clk@21 (legal negative-removal margin -> clean 0).
    #20 rst_n = 1'b1;
    #1  clk = 1'b1;
    #6;
    $display("CDC_RR_LEGAL q1=%b q2=%b", q1, q2);
    clk = 1'b0; rst_n = 1'b0;
    // Violate recovery/removal: rst_n@40, clk@43 (in (42, 46)) -> X!
    #13 rst_n = 1'b1;
    #3  clk = 1'b1;
    #6;
    $display("CDC_RR_VIOL q1=%b q2=%b", q1, q2);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_NE(out.res.stdout_text.find("CDC_RR_LEGAL q1=0 q2=0"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("CDC_RR_VIOL q1=x q2=x"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_GE(out.stats.timing_violations, 2u);
}

TEST(SvppGlsNotifierTimingTest, SramMacroWrapperNegRecRemAndInfeasibleDiag) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module sram_rr_macro (
  input wire clk,
  input wire rst_n,
  input wire [7:0] wdata,
  output reg [7:0] rdata
);
  reg notif = 1'b0;
  wire d_rst, d_clk;
  initial rdata = 8'h00;
  always @(posedge d_clk or negedge d_rst) begin
    if (!d_rst) rdata <= 8'h00;
    else rdata <= wdata;
  end
  always @(notif) rdata <= 8'hxx;
  specify
    $recrem(posedge rst_n, posedge clk, 6, -2, notif, , , d_rst, d_clk);
  endspecify
endmodule

module sram_infeasible_macro (input wire clk, input wire d);
  reg notif = 1'b0;
  wire d_clk, d_d;
  specify
    // Legal default specify limits; SDF below annotates infeasible (-5, 3) where setup + hold <= 0.
    $setuphold(posedge clk, d, -1, 4, notif, , , d_clk, d_d);
  endspecify
endmodule

module top;
  logic clk = 0, rst_n = 0, d = 0;
  logic [7:0] wdata = 8'h7E;
  wire [7:0] rdata;
  sram_rr_macro u_sram (.clk(clk), .rst_n(rst_n), .wdata(wdata), .rdata(rdata));
  sram_infeasible_macro u_bad (.clk(clk), .d(d));

  initial begin
    #20 rst_n = 1'b1;
    #1  clk = 1'b1;
    #6;
    $display("SRAM_RR_LEGAL rdata=%h", rdata);
    clk = 1'b0; rst_n = 1'b0;
    #13 rst_n = 1'b1;
    #3  clk = 1'b1;
    #6;
    $display("SRAM_RR_VIOL rdata=%h", rdata);
    $finish;
  end
endmodule
)sv";

  constexpr std::string_view kInfeasibleSdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0")
  (TIMESCALE 1ns)
  (CELL
    (CELLTYPE "sram_infeasible_macro")
    (INSTANCE top.u_bad)
    (TIMINGCHECK
      (SETUPHOLD (posedge clk) d (-5:-5:-5) (3:3:3))
    )
  )
)
)sdf";

  auto out = RunGls(kSv, {}, kInfeasibleSdf);
  EXPECT_NE(out.res.stdout_text.find("SRAM_RR_LEGAL rdata=00"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_NE(out.res.stdout_text.find("SRAM_RR_VIOL rdata=xx"), std::string::npos)
      << out.res.stdout_text;
  bool found_infeasible = false;
  for (const auto& diag : out.diagnostics) {
    if (diag.kind == svpp::ir::SdfDiagKind::kInfeasibleNegativeLimit) {
      found_infeasible = true;
    }
  }
  EXPECT_TRUE(found_infeasible);
}

}  // namespace
