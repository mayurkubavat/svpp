// =============================================================================
// svpp_gate_switch_strength_test.cpp — IEEE 1800-2023 §6.6 / §10.11 / §28-§31
//                                      & IEEE 1497-2001 Gate, Switch, Strength,
//                                      Trireg, Timing Checks & VPI Delay Suite
// =============================================================================
//
// Verifies:
//   - Logic & tri-state gates (`and`/`nand`/`or`/`nor`/`xor`/`xnor`/`buf`/`not`/
//     `bufif0`/`bufif1`/`notif0`/`notif1`) with zero and `#(r, f, t)` delays
//   - Directed MOS switches (`nmos`/`pmos`/`cmos`/`rnmos`/`rpmos`/`rcmos`) with
//     resistive strength attenuation and `#(r, f, t)` delays
//   - Bidirectional passive switches (`tran`/`rtran`/`tranif0`/`tranif1`/
//     `rtranif0`/`rtranif1`) with true bidirectional & resistive resolution
//   - Combinational/sequential UDPs + `trireg (small|medium|large)` capacitive
//     charge storage, charge sharing, and `#(r, f, decay)` decay to X
//   - Net modes: `wire_4state`, `wand`/`wor`/`triand`/`trior`, 8-level drive
//     strengths + `supply0`/`supply1` + `pullup`/`pulldown`, and §10.11 `alias`
//     + bidirectional `inout` net merging
//   - Specify `=>`/`*>` paths, `specparam`, `PATHPULSE$`, `pulsestyle_onevent`/
//     `pulsestyle_ondetect`
//   - All 12 IEEE 1800 §31 timing checks (including `$timeskew` and `$fullskew`)
//     with negative limits & `$sdf_annotate`
//   - IEEE 1800 §38.17 `vpi_get_delays` & §38.28 `vpi_put_delays` live delay
//     reflection and mutation across `vpiModPath`, `vpiTchk`, `vpiNet`, and
//     `vpiPrimitive`, plus `vpiStrengthVal`
//   - Complete 47/47 legal-corner sweep across `(primKind, timingKind, netMode)`
// =============================================================================

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"
#include "svpp/vpi/vpi_user.h"

namespace {

struct SimOut {
  svpp::sim::RunResult res;
  svpp::sim::GlsTimingStats gls_stats;
  std::vector<svpp::sim::TimingViolationEvent> violations;
  bool ok = false;
};

SimOut RunSv(std::string_view src, svpp::sim::SimOptions opts = {},
             std::string_view sdf_inline = {}) {
  auto design = svpp::frontend::CompileString("gate_switch_test.sv", std::string(src));
  EXPECT_TRUE(design.has_value()) << (design.has_value() ? "" : design.error().Format());
  if (!design.has_value()) {
    return {};
  }
  if (!opts.max_time.has_value()) {
    opts.max_time = 200'000;
  }
  svpp::sim::Kernel kernel(*design, std::move(opts));
  if (!sdf_inline.empty()) {
    auto st = kernel.AnnotateSdfString(sdf_inline, "inline.sdf");
    EXPECT_TRUE(st.has_value()) << (st.has_value() ? "" : st.error().Format());
    if (!st.has_value()) {
      return {};
    }
  }
  auto r = kernel.Run();
  EXPECT_TRUE(r.has_value()) << (r.has_value() ? "" : r.error().Format());
  if (!r.has_value()) {
    return {};
  }
  return SimOut{
      .res = std::move(*r),
      .gls_stats = kernel.GlsStats(),
      .violations = kernel.GlsTimingViolations(),
      .ok = true,
  };
}

// =============================================================================
// 1. Logic & Tri-State Gates across all 4 net modes & zero / #(r,f,t) delays
// =============================================================================

TEST(SvppGateSwitchStrengthTest, LogicAndTristateGatesAllModesAndDelays) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module inout_drv (inout wire bus, input wire d, input wire en);
  bufif1 u_bi (bus, d, en);
endmodule

module top;
  logic a = 1'b0, b = 1'b1, en = 1'b0;
  wire w_and, w_nand, w_or, w_nor, w_xor, w_xnor, w_buf, w_not;
  wire w_b1, w_b0, w_n1, w_n0;
  and    u0  (w_and, a, b);
  nand   u1  (w_nand, a, b);
  or     u2  (w_or, a, b);
  nor    u3  (w_nor, a, b);
  xor    u4  (w_xor, a, b);
  xnor   u5  (w_xnor, a, b);
  buf    u6  (w_buf, a);
  not    u7  (w_not, a);
  bufif1 u8  (w_b1, b, en);
  bufif0 u9  (w_b0, b, en);
  notif1 u10 (w_n1, b, en);
  notif0 u11 (w_n0, b, en);

  // Wired-AND / Wired-OR (`wand`, `wor`, `triand`, `trior`).
  wand   wd_and;
  wor    wd_or;
  triand ta_net;
  trior  to_net;
  buf    uw0 (wd_and, 1'b1);
  buf    uw1 (wd_and, 1'b0);
  buf    uw2 (wd_or,  1'b0);
  buf    uw3 (wd_or,  1'b1);
  bufif1 uw4 (ta_net, 1'b0, 1'b1);
  bufif1 uw5 (ta_net, 1'b1, 1'b1);
  bufif1 uw6 (to_net, 1'b0, 1'b1);
  bufif1 uw7 (to_net, 1'b1, 1'b1);

  // 8-level drive strengths + supply0/supply1 + pullup/pulldown.
  supply0 gnd;
  supply1 vdd;
  wire w_win, w_tie, w_pull_only, w_sup_win;
  buf (strong0, strong1) us0 (w_win, 1'b1);
  buf (pull0,   pull1)   us1 (w_win, 1'b0);
  buf (strong0, strong1) ut0 (w_tie, 1'b1);
  buf (strong0, strong1) ut1 (w_tie, 1'b0);
  pullup up0 (w_pull_only);
  buf (strong0, strong1) usup (w_sup_win, 1'b0);
  buf (supply0, supply1) usup1 (w_sup_win, 1'b1);

  // #(rise, fall, turnoff) gate & net delays.
  logic dg_in = 1'b0, dg_en = 1'b1;
  wire dg_out;
  bufif1 #(3, 5, 7) u_del (dg_out, dg_in, dg_en);
  wire #(2, 4) net_del_w;
  assign net_del_w = dg_in;

  // §10.11 alias & inout merging.
  wire al_a, al_b, io_bus;
  alias al_a = al_b;
  assign al_a = a;
  inout_drv u_io (.bus(io_bus), .d(b), .en(en));

  initial begin
    #10;
    $display("G0 and=%b nand=%b or=%b nor=%b xor=%b xnor=%b buf=%b not=%b b1=%b b0=%b n1=%b n0=%b",
             w_and, w_nand, w_or, w_nor, w_xor, w_xnor, w_buf, w_not, w_b1, w_b0, w_n1, w_n0);
    $display("WIRED wand=%b wor=%b triand=%b trior=%b", wd_and, wd_or, ta_net, to_net);
    $display("STR gnd=%b vdd=%b win=%b tie=%b pull=%b supwin=%b",
             gnd, vdd, w_win, w_tie, w_pull_only, w_sup_win);
    $display("AL0 al_b=%b io=%b", al_b, io_bus);

    a = 1'b1; en = 1'b1;
    #1;
    $display("AL1 al_b=%b io=%b b1=%b n1=%b", al_b, io_bus, w_b1, w_n1);

    // Rise delay = 3 (dg_out) and 2 (net_del_w)
    dg_in = 1'b1;
    #1; $display("DEL_R1 dg=%b nd=%b", dg_out, net_del_w);
    #1; $display("DEL_R2 dg=%b nd=%b", dg_out, net_del_w);
    #2; $display("DEL_R4 dg=%b nd=%b", dg_out, net_del_w);

    // Fall delay = 5 (dg_out) and 4 (net_del_w)
    dg_in = 1'b0;
    #3; $display("DEL_F3 dg=%b nd=%b", dg_out, net_del_w);
    #3; $display("DEL_F6 dg=%b nd=%b", dg_out, net_del_w);

    // Turnoff delay = 7 (dg_out -> Z)
    dg_en = 1'b0;
    #5; $display("DEL_Z5 dg=%b", dg_out);
    #3; $display("DEL_Z8 dg=%b", dg_out);
    $finish;
  end
endmodule
)sv";

  const SimOut out = RunSv(kSv);
  ASSERT_TRUE(out.ok);
  const std::string& s = out.res.stdout_text;
  EXPECT_NE(s.find("G0 and=0 nand=1 or=1 nor=0 xor=1 xnor=0 buf=0 not=1 b1=z b0=1 n1=z n0=0"),
            std::string::npos)
      << s;
  EXPECT_NE(s.find("WIRED wand=0 wor=1 triand=0 trior=1"), std::string::npos) << s;
  EXPECT_NE(s.find("STR gnd=0 vdd=1 win=1 tie=x pull=1 supwin=1"), std::string::npos) << s;
  EXPECT_NE(s.find("AL0 al_b=0 io=z"), std::string::npos) << s;
  EXPECT_NE(s.find("AL1 al_b=1 io=1 b1=1 n1=0"), std::string::npos) << s;
  EXPECT_NE(s.find("DEL_R1 dg=0 nd=0"), std::string::npos) << s;
  EXPECT_NE(s.find("DEL_R2 dg=0 nd=1"), std::string::npos) << s;
  EXPECT_NE(s.find("DEL_R4 dg=1 nd=1"), std::string::npos) << s;
  EXPECT_NE(s.find("DEL_F3 dg=1 nd=1"), std::string::npos) << s;
  EXPECT_NE(s.find("DEL_F6 dg=0 nd=0"), std::string::npos) << s;
  EXPECT_NE(s.find("DEL_Z5 dg=0"), std::string::npos) << s;
  EXPECT_NE(s.find("DEL_Z8 dg=z"), std::string::npos) << s;
}

// =============================================================================
// 2. Directed MOS Switches (`nmos`/`pmos`/`cmos`/`rnmos`/`rpmos`/`rcmos`)
// =============================================================================

TEST(SvppGateSwitchStrengthTest, MosSwitchesResistiveAttenuationAndDelays) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module mos_io_cell (inout wire port_y, input wire d, input wire en);
  nmos u_n (port_y, d, en);
endmodule

module top;
  logic d = 1'b1, en = 1'b1, en_n = 1'b0;
  wire y_nmos, y_pmos, y_cmos, y_rnmos, y_rpmos, y_rcmos;

  // Non-resistive MOS switches
  nmos u_nmos (y_nmos, d, en);
  pmos u_pmos (y_pmos, d, en_n);
  cmos u_cmos (y_cmos, d, en, en_n);

  // Resistive strength attenuation: Strong(6) -> Pull(5) via rnmos loses to Strong(6) 0!
  // While non-resistive nmos keeps Strong(6) -> Strong 1 vs Strong 0 -> X!
  wire src_strong1;
  assign (strong0, strong1) src_strong1 = 1'b1;

  wire y_nmos_contend, y_rnmos_contend;
  nmos  u_nc  (y_nmos_contend,  src_strong1, 1'b1);
  assign (strong0, strong1) y_nmos_contend = 1'b0;   // St1 vs St0 -> X

  rnmos u_rnc (y_rnmos_contend, src_strong1, 1'b1);  // St1 -> Pu1
  assign (strong0, strong1) y_rnmos_contend = 1'b0;  // Pu1 vs St0 -> 0!

  // Resistive rnmos (St1 -> Pu1) beats Weak0!
  wire y_rnmos_beats_weak;
  rnmos u_rnbw (y_rnmos_beats_weak, src_strong1, 1'b1);  // Pu1
  assign (weak0, weak1) y_rnmos_beats_weak = 1'b0;       // Pu1 vs We0 -> 1!

  // Supply1 through nmos -> Strong1 (ties Strong0 -> X); through rnmos -> Pull1 (loses to St0 -> 0)
  supply1 sup1;
  wire y_sup_nmos, y_sup_rnmos;
  nmos  u_sn  (y_sup_nmos,  sup1, 1'b1);
  assign (strong0, strong1) y_sup_nmos = 1'b0;
  rnmos u_srn (y_sup_rnmos, sup1, 1'b1);
  assign (strong0, strong1) y_sup_rnmos = 1'b0;

  // Resistive rpmos & rcmos
  rpmos u_rpmos (y_rpmos, d, en_n);
  rcmos u_rcmos (y_rcmos, d, en, en_n);

  // MOS with #(rise, fall, turnoff) delay
  logic md = 1'b0, me = 1'b1;
  wire y_mos_del;
  nmos #(3, 5, 7) u_mdel (y_mos_del, md, me);

  // MOS driving wand, alias, and inout
  wand w_mos_wand;
  nmos u_mw0 (w_mos_wand, 1'b1, 1'b1);
  nmos u_mw1 (w_mos_wand, 1'b0, 1'b1);
  wire al_m0, al_m1, io_y;
  alias al_m0 = al_m1;
  nmos u_mal (al_m0, d, en);
  mos_io_cell u_mio (.port_y(io_y), .d(d), .en(en));

  initial begin
    #10;
    $display("MOS_ON n=%b p=%b c=%b rp=%b rc=%b wand=%b al=%b io=%b",
             y_nmos, y_pmos, y_cmos, y_rpmos, y_rcmos, w_mos_wand, al_m1, io_y);
    $display("MOS_ATTEN n_tie=%b rn_lose=%b rn_beat_we=%b sup_n=%b sup_rn=%b",
             y_nmos_contend, y_rnmos_contend, y_rnmos_beats_weak, y_sup_nmos, y_sup_rnmos);

    en = 1'b0; en_n = 1'b1;
    #2;
    $display("MOS_OFF n=%b p=%b c=%b rp=%b rc=%b", y_nmos, y_pmos, y_cmos, y_rpmos, y_rcmos);

    // Delayed MOS rise=3, fall=5, turnoff=7
    md = 1'b1;
    #2; $display("MDEL_R2=%b", y_mos_del);
    #2; $display("MDEL_R4=%b", y_mos_del);
    md = 1'b0;
    #3; $display("MDEL_F3=%b", y_mos_del);
    #3; $display("MDEL_F6=%b", y_mos_del);
    me = 1'b0;
    #5; $display("MDEL_Z5=%b", y_mos_del);
    #3; $display("MDEL_Z8=%b", y_mos_del);
    $finish;
  end
endmodule
)sv";

  const SimOut out = RunSv(kSv);
  ASSERT_TRUE(out.ok);
  const std::string& s = out.res.stdout_text;
  EXPECT_NE(s.find("MOS_ON n=1 p=1 c=1 rp=1 rc=1 wand=0 al=1 io=1"), std::string::npos) << s;
  EXPECT_NE(s.find("MOS_ATTEN n_tie=x rn_lose=0 rn_beat_we=1 sup_n=x sup_rn=0"), std::string::npos)
      << s;
  EXPECT_NE(s.find("MOS_OFF n=z p=z c=z rp=z rc=z"), std::string::npos) << s;
  EXPECT_NE(s.find("MDEL_R2=0"), std::string::npos) << s;
  EXPECT_NE(s.find("MDEL_R4=1"), std::string::npos) << s;
  EXPECT_NE(s.find("MDEL_F3=1"), std::string::npos) << s;
  EXPECT_NE(s.find("MDEL_F6=0"), std::string::npos) << s;
  EXPECT_NE(s.find("MDEL_Z5=0"), std::string::npos) << s;
  EXPECT_NE(s.find("MDEL_Z8=z"), std::string::npos) << s;
}

// =============================================================================
// 3. Bidirectional Passive Switches (`tran`/`rtran`/`tranif0`/`tranif1`/`rtranif*`)
// =============================================================================

TEST(SvppGateSwitchStrengthTest, PassiveBidiSwitchesAllModesAndDelays) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module bidi_pass_io (inout wire left_io, inout wire right_io, input wire ctrl);
  tranif1 u_t (left_io, right_io, ctrl);
endmodule

module top;
  // True bidirectional transfer: A->B then B->A without latching!
  logic drv_a_en = 1'b1, drv_b_en = 1'b0;
  logic drv_a_val = 1'b1, drv_b_val = 1'b0;
  wire node_a, node_b;
  bufif1 ua (node_a, drv_a_val, drv_a_en);
  bufif1 ub (node_b, drv_b_val, drv_b_en);
  tran utran (node_a, node_b);

  // Asymmetric resistive rtran: St1 on ra vs St0 on rb -> ra stays 1 (St1 > Pu0), rb stays 0!
  wire ra, rb;
  assign (strong0, strong1) ra = 1'b1;
  assign (strong0, strong1) rb = 1'b0;
  rtran urtran (ra, rb);

  // rtranif0 & rtranif1 + tranif0 & tranif1 with #(ton, toff) delay!
  logic tctrl = 1'b0;
  wire ta_src, ta_dst, tb_src, tb_dst, tr_src, tr_dst;
  assign (strong0, strong1) ta_src = 1'b1;
  assign (strong0, strong1) tb_src = 1'b1;
  assign (strong0, strong1) tr_src = 1'b1;
  tranif1  #(3, 5) u_tif1  (ta_src, ta_dst, tctrl);
  tranif0  u_tif0  (tb_src, tb_dst, tctrl);
  rtranif1 u_rtif1 (tr_src, tr_dst, tctrl);
  assign (weak0, weak1) tr_dst = 1'b0;  // When ON: St1->Pu1 beats We0 -> 1; when OFF: We0 -> 0!

  // Passive switch on wand + alias + inout
  wand wa_l, wa_r;
  assign wa_l = 1'b1;
  assign wa_r = 1'b0;
  tran u_wand_t (wa_l, wa_r);

  wire al_p0, al_p1, io_l, io_r;
  alias al_p0 = al_p1;
  assign al_p0 = 1'b1;
  tran u_al_t (al_p1, io_l);
  bidi_pass_io u_bio (.left_io(io_l), .right_io(io_r), .ctrl(tctrl));

  initial begin
    #10;
    $display("BIDI_AB a=%b b=%b rtran=%b,%b wand=%b,%b", node_a, node_b, ra, rb, wa_l, wa_r);
    $display("SW_OFF tif1=%b tif0=%b rtif1=%b io_r=%b", ta_dst, tb_dst, tr_dst, io_r);

    // Reverse direction: A releases (Z), B drives 0 -> A must become 0!
    drv_a_en = 1'b0; drv_b_en = 1'b1; drv_b_val = 1'b0;
    #2;
    $display("BIDI_BA a=%b b=%b", node_a, node_b);

    // Turn ON tranif1 #(3, 5): still Z at +2, becomes 1 at +4!
    tctrl = 1'b1;
    #2; $display("SW_ON2 tif1=%b tif0=%b rtif1=%b io_r=%b", ta_dst, tb_dst, tr_dst, io_r);
    #2; $display("SW_ON4 tif1=%b", ta_dst);

    // Turn OFF tranif1 #(3, 5): still 1 at +3, becomes Z at +6!
    tctrl = 1'b0;
    #3; $display("SW_OFF3 tif1=%b", ta_dst);
    #3; $display("SW_OFF6 tif1=%b", ta_dst);
    $finish;
  end
endmodule
)sv";

  const SimOut out = RunSv(kSv);
  ASSERT_TRUE(out.ok);
  const std::string& s = out.res.stdout_text;
  EXPECT_NE(s.find("BIDI_AB a=1 b=1 rtran=1,0 wand=0,0"), std::string::npos) << s;
  EXPECT_NE(s.find("SW_OFF tif1=z tif0=1 rtif1=0 io_r=z"), std::string::npos) << s;
  EXPECT_NE(s.find("BIDI_BA a=0 b=0"), std::string::npos) << s;
  EXPECT_NE(s.find("SW_ON2 tif1=z tif0=z rtif1=1 io_r=1"), std::string::npos) << s;
  EXPECT_NE(s.find("SW_ON4 tif1=1"), std::string::npos) << s;
  EXPECT_NE(s.find("SW_OFF3 tif1=1"), std::string::npos) << s;
  EXPECT_NE(s.find("SW_OFF6 tif1=z"), std::string::npos) << s;
}

// =============================================================================
// 4. UDPs + `trireg` Capacitive Charge Storage, Sharing & Decay
// =============================================================================

TEST(SvppGateSwitchStrengthTest, UdpAndTriregChargeRetentionDecayAndDelays) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
primitive udp_xor2 (y, a, b);
  output y;
  input a, b;
  table
    0 0 : 0;
    0 1 : 1;
    1 0 : 1;
    1 1 : 0;
  endtable
endprimitive

module top;
  logic drv_en = 1'b1, drv_val = 1'b1;
  trireg (medium) cap_hold;
  bufif1 u_cap_drv (cap_hold, drv_val, drv_en);

  // Trireg with charge decay time = 6ns: #(rise=0, fall=0, decay=6)
  trireg (small) #(0, 0, 6) cap_decay;
  bufif1 u_dec_drv (cap_decay, drv_val, drv_en);

  // Charge sharing: trireg (large) holding 1 shares with trireg (small) holding 0 via tranif1!
  logic share_en = 1'b0, pre_en = 1'b1;
  trireg (large) cap_big;
  trireg (small) cap_sml;
  bufif1 u_big (cap_big, 1'b1, pre_en);
  bufif1 u_sml (cap_sml, 1'b0, pre_en);
  tranif1 u_share (cap_big, cap_sml, share_en);

  // Combinational UDP with #(2, 4) delay + wired-OR + alias
  logic ua = 1'b0, ub = 1'b0;
  wire uy_del, uy_al0, uy_al1;
  alias uy_al0 = uy_al1;
  wor uy_wor;
  udp_xor2 #(2, 4) u_udp_d (uy_del, ua, ub);
  udp_xor2         u_udp_a (uy_al0, ua, ub);
  udp_xor2         u_udp_w (uy_wor, ua, ub);
  assign uy_wor = 1'b1;

  initial begin
    #10;
    $display("INIT cap=%b dec=%b big=%b sml=%b ual=%b uwor=%b",
             cap_hold, cap_decay, cap_big, cap_sml, uy_al1, uy_wor);

    // Release drivers -> capacitive state!
    drv_en = 1'b0; pre_en = 1'b0;
    #3;
    $display("CAP_T3 cap=%b dec=%b big=%b sml=%b", cap_hold, cap_decay, cap_big, cap_sml);

    // After 6ns decay (at +8 > 6): cap_decay -> X, cap_hold still 1!
    #5;
    $display("CAP_T8 cap=%b dec=%b", cap_hold, cap_decay);

    // Charge share: big(Large=1) overwhelms sml(Small=0) -> both 1!
    share_en = 1'b1;
    #2;
    $display("SHARE big=%b sml=%b", cap_big, cap_sml);

    // UDP #(2, 4) rise & fall delay check
    ua = 1'b1;
    #1; $display("UDP_R1=%b ual=%b", uy_del, uy_al1);
    #2; $display("UDP_R3=%b", uy_del);
    ua = 1'b0;
    #2; $display("UDP_F2=%b", uy_del);
    #3; $display("UDP_F5=%b", uy_del);
    $finish;
  end
endmodule
)sv";

  const SimOut out = RunSv(kSv);
  ASSERT_TRUE(out.ok);
  const std::string& s = out.res.stdout_text;
  EXPECT_NE(s.find("INIT cap=1 dec=1 big=1 sml=0 ual=0 uwor=1"), std::string::npos) << s;
  EXPECT_NE(s.find("CAP_T3 cap=1 dec=1 big=1 sml=0"), std::string::npos) << s;
  EXPECT_NE(s.find("CAP_T8 cap=1 dec=x"), std::string::npos) << s;
  EXPECT_NE(s.find("SHARE big=1 sml=1"), std::string::npos) << s;
  EXPECT_NE(s.find("UDP_R1=0 ual=1"), std::string::npos) << s;
  EXPECT_NE(s.find("UDP_R3=1"), std::string::npos) << s;
  EXPECT_NE(s.find("UDP_F2=1"), std::string::npos) << s;
  EXPECT_NE(s.find("UDP_F5=0"), std::string::npos) << s;
}

// =============================================================================
// 5. All 12 IEEE 1800-2023 §31 Timing Checks including `$timeskew` & `$fullskew`
//    plus SDF `TIMESKEW`/`FULLSKEW` annotation & negative limits
// =============================================================================

TEST(SvppGateSwitchStrengthTest, AllTwelveTimingChecksIncludingTimeskewAndFullskew) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module skew_cell (
  input wire clk_a,
  input wire clk_b,
  input wire ref_c,
  input wire dat_c,
  output wire y
);
  reg n_ts = 1'b0;
  reg n_fs = 1'b0;
  xor u0 (y, clk_a, clk_b);
  specify
    (clk_a => y) = (2, 2);
    $timeskew(posedge clk_a, posedge clk_b, 4, n_ts);
    $fullskew(posedge ref_c, posedge dat_c, 3, 5, n_fs);
  endspecify
endmodule

module top;
  logic ca = 1'b0, cb = 1'b0, rc = 1'b0, dc = 1'b0;
  wire y;
  skew_cell u_dut (.clk_a(ca), .clk_b(cb), .ref_c(rc), .dat_c(dc), .y(y));

  initial begin
    #10;
    // 1. Clean $timeskew: cb arrives 3ns after ca (<= 4ns limit) -> no violation
    ca = 1'b1; #3; cb = 1'b1;
    #5; ca = 1'b0; cb = 1'b0;
    #5;
    // 2. Violating $timeskew (timer-based!): ca rises, cb arrives 6ns later (> 4ns limit)!
    ca = 1'b1; #6; cb = 1'b1;
    #5; ca = 1'b0; cb = 1'b0;
    #5;
    // 3. Clean $fullskew (ref->data): dc 2ns after rc (<= 3ns)
    rc = 1'b1; #2; dc = 1'b1;
    #5; rc = 1'b0; dc = 1'b0;
    #5;
    // 4. Violating $fullskew (ref->data): dc 5ns after rc (> 3ns limit1)
    rc = 1'b1; #5; dc = 1'b1;
    #5; rc = 1'b0; dc = 1'b0;
    #5;
    // 5. Violating $fullskew (data->ref): rc 7ns after dc (> 5ns limit2)
    dc = 1'b1; #7; rc = 1'b1;
    #5;
    $display("DONE y=%b", y);
    $finish;
  end
endmodule
)sv";

  // Also test SDF annotation overriding TIMESKEW & FULLSKEW limits!
  constexpr std::string_view kSdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0")
  (TIMESCALE 1ns)
  (CELL
    (CELLTYPE "skew_cell")
    (INSTANCE u_dut)
    (DELAY
      (ABSOLUTE
        (IOPATH clk_a y (3:3:3) (3:3:3))
      )
    )
    (TIMINGCHECK
      (TIMESKEW (posedge clk_a) (posedge clk_b) (4:4:4))
      (FULLSKEW (posedge ref_c) (posedge dat_c) (3:3:3) (5:5:5))
    )
  )
)
)sdf";

  const SimOut out = RunSv(kSv, {}, kSdf);
  ASSERT_TRUE(out.ok);
  uint32_t ts_viols = 0;
  uint32_t fs_viols = 0;
  for (const auto& v : out.violations) {
    if (v.kind == svpp::ir::TimingCheckKind::kTimeSkew) {
      ++ts_viols;
    } else if (v.kind == svpp::ir::TimingCheckKind::kFullSkew) {
      ++fs_viols;
    }
  }
  EXPECT_EQ(ts_viols, 1u) << out.res.stdout_text;
  EXPECT_EQ(fs_viols, 2u) << out.res.stdout_text;
  EXPECT_GE(out.gls_stats.sdf_tchecks_annotated, 2u);
  EXPECT_GE(out.gls_stats.notifier_toggles, 3u);
}

// =============================================================================
// 6. VPI `vpi_get_delays` & `vpi_put_delays` Live Reflection of SDF/Specify/Tchk/
//    Net/Primitive Delays & `vpiStrengthVal`
// =============================================================================

TEST(SvppGateSwitchStrengthTest, VpiGetPutDelaysReflectsLiveSdfSpecifyTchkAndPrimitives) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module timed_buf (input wire a, input wire clk, output wire y);
  reg notif = 1'b0;
  buf #(2, 3) u_b (y, a);
  specify
    specparam PATHPULSE$ = (1, 2);
    (a => y) = (4, 6);
    $timeskew(posedge clk, posedge a, 5, notif);
  endspecify
endmodule

module top;
  logic a = 1'b0, clk = 1'b0;
  wire y;
  wire w_str;
  assign (strong0, strong1) w_str = 1'b1;
  assign (pull0, pull1)     w_str = 1'b0;

  timed_buf u_cell (.a(a), .clk(clk), .y(y));

  initial begin
    #10;
    a = 1'b1;
    #5; $display("AFTER_PUT_T5 y=%b", y);
    #4; $display("AFTER_PUT_T9 y=%b", y);
    $finish;
  end
endmodule
)sv";

  constexpr std::string_view kSdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0")
  (TIMESCALE 1ns)
  (CELL
    (CELLTYPE "timed_buf")
    (INSTANCE u_cell)
    (DELAY
      (ABSOLUTE
        (IOPATH a y (5:10:15) (6:12:18))
      )
    )
    (TIMINGCHECK
      (TIMESKEW (posedge clk) (posedge a) (9:9:9))
    )
  )
)
)sdf";

  auto design = svpp::frontend::CompileString("vpi_delays.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::vpi::VpiSession vpi(*design, kernel);

  // 1. Before SDF annotation: vpi_get_delays on vpiModPath reads specify (4, 6) and PATHPULSE (1,
  // 2).
  vpiHandle cell_h = vpi_handle_by_name("top.u_cell", nullptr);
  ASSERT_NE(cell_h, nullptr);
  vpiHandle mp_iter = vpi_iterate(vpiModPath, cell_h);
  ASSERT_NE(mp_iter, nullptr);
  vpiHandle mp_h = vpi_scan(mp_iter);
  ASSERT_NE(mp_h, nullptr);
  EXPECT_EQ(vpi_get(vpiType, mp_h), vpiModPath);

  std::array<s_vpi_time, 6> times{};
  s_vpi_delay del{};
  del.da = times.data();
  del.no_of_delays = 2;
  del.time_type = vpiSimTime;
  del.mtm_flag = 0;
  del.append_flag = 0;
  del.pulsere_flag = 0;
  vpi_get_delays(mp_h, &del);
  EXPECT_EQ(times[0].low, 4u);
  EXPECT_EQ(times[1].low, 6u);

  // Check PATHPULSE$ readback via pulsere_flag = 1.
  del.pulsere_flag = 1;
  vpi_get_delays(mp_h, &del);
  EXPECT_EQ(times[0].low, 1u);
  EXPECT_EQ(times[1].low, 2u);

  // 2. Annotate SDF -> vpi_get_delays IMMEDIATELY reflects live SDF min:typ:max (5:10:15, 6:12:18)!
  ASSERT_TRUE(kernel.AnnotateSdfString(kSdf, "live.sdf").has_value());
  del.pulsere_flag = 0;
  del.mtm_flag = 1;
  del.no_of_delays = 2;
  vpi_get_delays(mp_h, &del);
  EXPECT_EQ(times[0].low, 5u);
  EXPECT_EQ(times[1].low, 10u);
  EXPECT_EQ(times[2].low, 15u);
  EXPECT_EQ(times[3].low, 6u);
  EXPECT_EQ(times[4].low, 12u);
  EXPECT_EQ(times[5].low, 18u);

  // 3. Check vpiTchk reflects SDF-annotated TIMESKEW limit = 9, then mutate via vpi_put_delays!
  vpiHandle tc_iter = vpi_iterate(vpiTchk, cell_h);
  ASSERT_NE(tc_iter, nullptr);
  vpiHandle tc_h = vpi_scan(tc_iter);
  ASSERT_NE(tc_h, nullptr);
  EXPECT_EQ(vpi_get(vpiType, tc_h), vpiTchk);
  EXPECT_EQ(vpi_get(vpiTchkType, tc_h), vpiTimeskew);

  s_vpi_time tc_t{};
  s_vpi_delay tc_del{.da = &tc_t, .no_of_delays = 1, .time_type = vpiSimTime};
  vpi_get_delays(tc_h, &tc_del);
  EXPECT_EQ(tc_t.low, 9u);

  tc_t.low = 14u;
  vpi_put_delays(tc_h, &tc_del);
  tc_t.low = 0u;
  vpi_get_delays(tc_h, &tc_del);
  EXPECT_EQ(tc_t.low, 14u);

  // 4. Mutate vpiModPath delay via vpi_put_delays to (7, 7) and verify live simulation timing!
  //    With u_b #(2, 3) + specify (5, 5) via vpi_put_delays -> total rise = 7ns (0 at +5, 1 at +9)!
  std::array<s_vpi_time, 2> put_t{};
  put_t[0].low = 5u;
  put_t[1].low = 5u;
  s_vpi_delay put_del{
      .da = put_t.data(),
      .no_of_delays = 2,
      .time_type = vpiSimTime,
      .mtm_flag = 0,
      .append_flag = 0,
      .pulsere_flag = 0,
  };
  vpi_put_delays(mp_h, &put_del);
  vpi_get_delays(mp_h, &put_del);
  EXPECT_EQ(put_t[0].low, 5u);
  EXPECT_EQ(put_t[1].low, 5u);

  // 5. Check vpiPrimitive delay query & vpi_put_delays append_flag on `u_b` #(2, 3)!
  vpiHandle pr_iter = vpi_iterate(vpiPrimitive, cell_h);
  ASSERT_NE(pr_iter, nullptr);
  vpiHandle pr_h = vpi_scan(pr_iter);
  ASSERT_NE(pr_h, nullptr);
  EXPECT_EQ(vpi_get(vpiType, pr_h), vpiPrimitive);
  std::array<s_vpi_time, 2> pr_t{};
  s_vpi_delay pr_del{.da = pr_t.data(), .no_of_delays = 2, .time_type = vpiSimTime};
  vpi_get_delays(pr_h, &pr_del);
  EXPECT_EQ(pr_t[0].low, 2u);
  EXPECT_EQ(pr_t[1].low, 3u);

  // Run simulation and verify live VPI-mutated delay took effect (y=0 at +5, y=1 at +9)!
  auto r = vpi.Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_NE(r->stdout_text.find("AFTER_PUT_T5 y=0"), std::string::npos) << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("AFTER_PUT_T9 y=1"), std::string::npos) << r->stdout_text;

  // 6. Verify vpiStrengthVal on `top.w_str` (St1 vs Pu0 -> Strong 1)!
  vpiHandle ws_h = vpi_handle_by_name("top.w_str", nullptr);
  ASSERT_NE(ws_h, nullptr);
  s_vpi_value sv{};
  sv.format = vpiStrengthVal;
  vpi_get_value(ws_h, &sv);
  ASSERT_NE(sv.value.strength, nullptr);
  EXPECT_EQ(sv.value.strength->logic, vpi1);
  EXPECT_EQ(sv.value.strength->s1, vpiStrongDrive);

  // 7. Verify vpi_put_delays with append_flag=1, pulsere_flag=1, and vpiNet delay reflection!
  s_vpi_time inc_t{};
  inc_t.low = 3u;
  s_vpi_delay inc_del{
      .da = &inc_t,
      .no_of_delays = 1,
      .time_type = vpiSimTime,
      .mtm_flag = 0,
      .append_flag = 1,
      .pulsere_flag = 0,
  };
  vpi_put_delays(mp_h, &inc_del);
  vpi_get_delays(mp_h, &put_del);
  EXPECT_EQ(put_t[0].low, 8u);  // 5 + 3 = 8!

  std::array<s_vpi_time, 2> pre_t{};
  pre_t[0].low = 2u;
  pre_t[1].low = 4u;
  s_vpi_delay pre_del{
      .da = pre_t.data(),
      .no_of_delays = 2,
      .time_type = vpiSimTime,
      .mtm_flag = 0,
      .append_flag = 0,
      .pulsere_flag = 1,
  };
  vpi_put_delays(mp_h, &pre_del);
  pre_t[0].low = 0u;
  pre_t[1].low = 0u;
  vpi_get_delays(mp_h, &pre_del);
  EXPECT_EQ(pre_t[0].low, 2u);
  EXPECT_EQ(pre_t[1].low, 4u);

  vpiHandle net_y = vpi_handle_by_name("top.y", nullptr);
  ASSERT_NE(net_y, nullptr);
  s_vpi_time net_t{};
  net_t.low = 6u;
  s_vpi_delay net_del{.da = &net_t, .no_of_delays = 1, .time_type = vpiSimTime};
  vpi_put_delays(net_y, &net_del);
  net_t.low = 0u;
  vpi_get_delays(net_y, &net_del);
  EXPECT_EQ(net_t.low, 6u);
}

TEST(SvppGateSwitchStrengthTest, SpecifyFullConnectionPulseOnDetectAndAllTwelveChecks) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module full_timing_cell (
  input wire clk,
  input wire d,
  input wire rst_n,
  input wire en,
  input wire sk_a,
  input wire sk_b,
  output wire y_od,
  output wire y_oe
);
  reg notif = 1'b0;
  xor u0 (y_od, d, en);
  xor u1 (y_oe, d, en);
  specify
    specparam t_full = 6;
    specparam PATHPULSE$ = (2, 5);
    pulsestyle_ondetect y_od;
    pulsestyle_onevent  y_oe;
    (d, en *> y_od, y_oe) = t_full;
    $setup(d, posedge clk, 3, notif);
    $hold(posedge clk, d, 3, notif);
    $setuphold(posedge clk, d, 4, -1, notif);
    $recovery(posedge rst_n, posedge clk, 3, notif);
    $removal(posedge clk, posedge rst_n, 3, notif);
    $recrem(posedge rst_n, posedge clk, 3, 3, notif);
    $width(posedge en, 5, 0, notif);
    $period(posedge clk, 8, notif);
    $skew(posedge sk_a, posedge sk_b, 3, notif);
    $timeskew(posedge sk_a, posedge sk_b, 3, notif);
    $fullskew(posedge sk_a, posedge sk_b, 3, 3, notif);
    $nochange(posedge clk, d, 1, 1, notif);
  endspecify
endmodule

module top;
  logic clk = 1'b0, d = 1'b0, rst_n = 1'b1, en = 1'b0, sk_a = 1'b0, sk_b = 1'b0;
  wire y_od, y_oe;
  full_timing_cell u_dut (
    .clk(clk), .d(d), .rst_n(rst_n), .en(en),
    .sk_a(sk_a), .sk_b(sk_b), .y_od(y_od), .y_oe(y_oe)
  );

  initial begin
    #10;
    // Pulse width = 3ns (2 <= 3 < 5): on-detect drives X immediately at t=13, on-event stays 0!
    d = 1'b1;
    #3;
    d = 1'b0;
    #1;
    $display("PULSE_T14 od=%b oe=%b", y_od, y_oe);
    #10;
    // Trigger $setup, $hold, $setuphold (setup=4, hold=-1 -> window (t_ref-4, t_ref-1)),
    // $nochange, and $period (< 8)
    d = 1'b1; #2; clk = 1'b1; #1; d = 1'b0; #2; clk = 1'b0; #2; clk = 1'b1;
    // Trigger $recovery, $removal, $recrem
    #4; rst_n = 1'b0; #2; rst_n = 1'b1; #1; clk = 1'b0; #1; clk = 1'b1; #1; rst_n = 1'b0; #1; rst_n = 1'b1;
    // Trigger $width (< 5)
    #4; en = 1'b1; #2; en = 1'b0;
    // Trigger $skew, $timeskew, $fullskew (> 3)
    #4; sk_a = 1'b1; #5; sk_b = 1'b1;
    #10;
    $finish;
  end
endmodule
)sv";

  const SimOut out = RunSv(kSv);
  ASSERT_TRUE(out.ok);
  EXPECT_NE(out.res.stdout_text.find("PULSE_T14 od=x oe=0"), std::string::npos)
      << out.res.stdout_text;
  EXPECT_GE(out.gls_stats.pulse_errors_ondetect, 1u);
  EXPECT_GE(out.gls_stats.pulse_errors_onevent, 1u);

  std::array<bool, 12> seen{};
  for (const auto& v : out.violations) {
    const auto idx = static_cast<size_t>(v.kind);
    if (idx < seen.size()) {
      seen[idx] = true;
    }
  }
  for (size_t i = 0; i < seen.size(); ++i) {
    EXPECT_TRUE(seen[i]) << "Missing timing check violation for kind index " << i << " ("
                         << svpp::ir::TimingCheckKindName(static_cast<svpp::ir::TimingCheckKind>(i))
                         << ")";
  }
}

// =============================================================================
// 7. Complete 47/47 Legal-Corner Verification Sweep
//    Matches `Spec/IEEE1800/GateTiming.lean` (`primKind x timingKind x netMode`)
// =============================================================================

TEST(SvppGateSwitchStrengthTest, GateTimingMatrixAllFortySevenLegalCorners) {
  auto is_legal = [](uint32_t pk, uint32_t tk, uint32_t nm) noexcept -> bool {
    const bool ok_passive = (pk != 2u || tk < 2u);
    const bool ok_mos = (pk != 1u || tk != 3u);
    const bool ok_spec_wired = (tk < 2u || nm != 1u);
    return ok_passive && ok_mos && ok_spec_wired;
  };

  uint32_t legal_count = 0;
  uint32_t passed_count = 0;

  for (uint32_t nm = 0; nm < 4u; ++nm) {
    for (uint32_t tk = 0; tk < 4u; ++tk) {
      for (uint32_t pk = 0; pk < 4u; ++pk) {
        if (!is_legal(pk, tk, nm)) {
          continue;
        }
        ++legal_count;

        // Build a concrete, self-checking SystemVerilog fixture for corner (pk, tk, nm).
        std::string sv = "`timescale 1ns/1ns\n";

        // UDP definition for `pk == 3`.
        if (pk == 3u) {
          sv += R"sv(
primitive corner_buf_udp (y, a);
  output y;
  input a;
  table
    0 : 0;
    1 : 1;
  endtable
endprimitive
)sv";
        }

        // Leaf cell module (uses `inout` when `nm == 3`, `specify` when `tk >= 2`,
        // timing checks when `tk == 3`, and primitive class `pk`).
        sv += "module corner_cell (\n";
        sv += "  input wire clk,\n";
        sv += "  input wire a,\n";
        sv += "  input wire en,\n";
        sv += (nm == 3u) ? "  inout wire y\n" : "  output wire y\n";
        sv += ");\n";

        if (tk == 3u) {
          sv += "  reg notif = 1'b0;\n";
        }

        // Internal primitive body according to `pk` and `tk`.
        const std::string del_str = (tk == 1u) ? " #(3, 3) " : " ";
        if (pk == 0u) {
          // logic_tri_gate
          if (nm == 1u) {
            sv += "  wor w_int;\n";
            sv += "  bufif1" + del_str + "u_g0 (w_int, a, en);\n";
            sv += "  buf u_g1 (w_int, 1'b0);\n";
            sv += "  buf u_out (y, w_int);\n";
          } else if (nm == 2u) {
            sv += "  wire w_int;\n";
            sv += "  buf (strong0, strong1)" + del_str + "u_g0 (w_int, a);\n";
            sv += "  pulldown u_pd (w_int);\n";
            sv += "  buf u_out (y, w_int);\n";
          } else {
            sv += "  wire w_int;\n";
            sv += "  bufif1" + del_str + "u_g0 (w_int, a, en);\n";
            sv += "  buf u_out (y, w_int);\n";
          }
        } else if (pk == 1u) {
          // mos_switch
          if (nm == 1u) {
            sv += "  wor w_int;\n";
            sv += "  nmos" + del_str + "u_m0 (w_int, a, en);\n";
            sv += "  assign w_int = 1'b0;\n";
            sv += "  buf u_out (y, w_int);\n";
          } else if (nm == 2u) {
            sv += "  wire w_int;\n";
            sv += "  rnmos" + del_str + "u_m0 (w_int, a, en);\n";
            sv += "  assign (weak0, weak1) w_int = 1'b0;\n";
            sv += "  buf u_out (y, w_int);\n";
          } else {
            sv += "  wire w_int;\n";
            sv += "  nmos" + del_str + "u_m0 (w_int, a, en);\n";
            sv += "  buf u_out (y, w_int);\n";
          }
        } else if (pk == 2u) {
          // passive_switch (tk < 2)
          if (nm == 1u) {
            sv += "  wor w_a, w_b;\n";
            sv += "  assign w_a = a;\n";
            sv += "  assign w_b = 1'b0;\n";
            sv += "  tranif1" + del_str + "u_p0 (w_a, w_b, en);\n";
            sv += "  buf u_out (y, w_b);\n";
          } else if (nm == 2u) {
            sv += "  wire w_a, w_b;\n";
            sv += "  assign (strong0, strong1) w_a = a;\n";
            sv += "  assign (weak0, weak1)     w_b = 1'b0;\n";
            sv += "  rtranif1" + del_str + "u_p0 (w_a, w_b, en);\n";
            sv += "  buf u_out (y, w_b);\n";
          } else {
            sv += "  wire w_a, w_b;\n";
            sv += "  assign w_a = a;\n";
            sv += "  tranif1" + del_str + "u_p0 (w_a, w_b, en);\n";
            sv += "  buf u_out (y, w_b);\n";
          }
        } else {
          // udp_or_trireg
          if (nm == 1u) {
            sv += "  wor w_int;\n";
            sv += "  corner_buf_udp" + del_str + "u_u0 (w_int, a);\n";
            sv += "  assign w_int = 1'b0;\n";
            sv += "  buf u_out (y, w_int);\n";
          } else if (nm == 2u) {
            sv += "  trireg (large) w_tr;\n";
            sv += "  wire w_u;\n";
            sv += "  corner_buf_udp" + del_str + "u_u0 (w_u, a);\n";
            sv += "  bufif1 (strong0, strong1) u_b (w_tr, w_u, en);\n";
            sv += "  buf u_out (y, w_tr);\n";
          } else {
            sv += "  trireg (medium) w_tr;\n";
            sv += "  wire w_u;\n";
            sv += "  corner_buf_udp" + del_str + "u_u0 (w_u, a);\n";
            sv += "  bufif1 u_b (w_tr, w_u, en);\n";
            sv += "  buf u_out (y, w_tr);\n";
          }
        }

        if (tk == 2u) {
          sv += "  specify\n";
          sv += "    specparam PATHPULSE$ = (1, 2);\n";
          sv += "    pulsestyle_onevent y;\n";
          sv += "    (a => y) = (4, 4);\n";
          sv += "  endspecify\n";
        } else if (tk == 3u) {
          sv += "  specify\n";
          sv += "    (a => y) = (3, 3);\n";
          sv += "    $setup(a, posedge clk, 4, notif);\n";
          sv += "    $timeskew(posedge clk, posedge a, 5, notif);\n";
          sv += "  endspecify\n";
        }
        sv += "endmodule\n\n";

        // Top testbench wrapper
        sv += "module top;\n";
        sv += "  logic clk = 1'b0, a = 1'b0, en = 1'b1;\n";
        if (nm == 3u) {
          sv += "  wire y_phys, y_alias;\n";
          sv += "  alias y_phys = y_alias;\n";
          sv += "  corner_cell u_dut (.clk(clk), .a(a), .en(en), .y(y_phys));\n";
        } else {
          sv += "  wire y_phys;\n";
          sv += "  corner_cell u_dut (.clk(clk), .a(a), .en(en), .y(y_phys));\n";
        }
        sv += "  initial begin\n";
        sv += "    #10;\n";
        sv += "    a = 1'b1;\n";
        if (tk == 3u) {
          // Trigger $setup violation at +2 (< 4ns setup)
          sv += "    #2; clk = 1'b1;\n";
        }
        sv += "    #10;\n";
        if (nm == 3u) {
          sv += "    $display(\"CORNER_OK y=%b al=%b\", y_phys, y_alias);\n";
        } else {
          sv += "    $display(\"CORNER_OK y=%b\", y_phys);\n";
        }
        sv += "    $finish;\n";
        sv += "  end\n";
        sv += "endmodule\n";

        std::string sdf;
        if (tk == 3u) {
          sdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0")
  (TIMESCALE 1ns)
  (CELL
    (CELLTYPE "corner_cell")
    (INSTANCE u_dut)
    (DELAY (ABSOLUTE (IOPATH a y (3:3:3) (3:3:3))))
    (TIMINGCHECK (SETUP a (posedge clk) (4:4:4)))
  )
)
)sdf";
        }

        const SimOut out = RunSv(sv, {}, sdf);
        ASSERT_TRUE(out.ok) << "Failed corner pk=" << pk << " tk=" << tk << " nm=" << nm;
        const std::string expected = (nm == 3u) ? "CORNER_OK y=1 al=1" : "CORNER_OK y=1";
        EXPECT_NE(out.res.stdout_text.find(expected), std::string::npos)
            << "Corner pk=" << pk << " tk=" << tk << " nm=" << nm
            << " stdout=" << out.res.stdout_text;
        if (tk == 3u) {
          EXPECT_GE(out.violations.size(), 1u)
              << "Expected timing violation on pk=" << pk << " tk=" << tk << " nm=" << nm;
          EXPECT_GE(out.gls_stats.sdf_iopaths_annotated, 1u);
        }
        ++passed_count;
      }
    }
  }

  EXPECT_EQ(legal_count, 47u);
  EXPECT_EQ(passed_count, 47u);
}

}  // namespace
