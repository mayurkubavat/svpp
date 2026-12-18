// =============================================================================
// svpp_gls_sdf_pulse_waiver_test.cpp — GLS Pulse Filtering, IEEE 1497-2001 SDF
// Corner Annotation, Per-Instance CDC Waivers (`tfile`) & Hier/Escaped Diagnostics
// =============================================================================
//
// Covers:
//   - GLS-30.4-PULSE-REJECT-ERROR (`pulse_reject_error_ondetect` &
//     `pulse_transport_onevent`) across all 4 cell classes.
//   - GLS-SDF-MIN-TYP-MAX-DELAY (`sdf_min_typ_max_corners`) across all 4 cell
//     classes (`$sdf_annotate`, `+mindelays`/`+typdelays`/`+maxdelays`,
//     `+nospecify`, `+notimingchecks`, `+delay_mode_zero`, `+delay_mode_unit`,
//     `ABSOLUTE`/`INCREMENT` `IOPATH` + `INTERCONNECT` + `PORT`).
//   - GLS-CDC-TFILE-WAIVERS (`cdc_sync_tfile_waiver`) across all 4 cell classes
//     (`PATH ... { tcheck_off; }`, `INSTANCE ... no_notifier`, `disable_tcheck`,
//     `+tfile=<path>`).
//   - GLS-SDF-HIER-DIAG (`sdf_hier_escaped_diag`) across all 4 cell classes
//     (`DIVIDER .` & `/`, escaped identifiers `\u_bus[0]`, relative `$sdf_annotate`
//     2nd arg, wildcards, and unannotated/celltype/missing-port/infeasible diags).
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/frontend/gls_sdf.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

struct ScopedTempFile {
  std::filesystem::path path;
  ScopedTempFile(std::string_view name, std::string_view content) {
    path = std::filesystem::temp_directory_path() / std::string(name);
    std::ofstream ofs(path);
    ofs << content;
  }
  ~ScopedTempFile() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

struct GlsRunOut {
  svpp::sim::RunResult res;
  svpp::sim::GlsTimingStats stats;
  std::vector<svpp::sim::TimingViolationEvent> violations;
  std::vector<svpp::ir::SdfDiagnostic> diagnostics;
  svpp::ir::SimDesign design;
};

GlsRunOut RunGls(std::string_view src, svpp::sim::SimOptions opts = {},
                 std::string_view sdf_inline = {}, std::string_view sdf_scope_path = {}) {
  auto design = svpp::frontend::CompileString("gls_sdf_test.sv", std::string(src));
  EXPECT_TRUE(design.has_value()) << (design.has_value() ? "" : design.error().Format());
  if (!design.has_value()) {
    return {};
  }
  if (!opts.max_time.has_value()) {
    opts.max_time = 200'000;
  }
  svpp::sim::Kernel kernel(*design, std::move(opts));
  if (!sdf_inline.empty()) {
    svpp::ScopeId sc = svpp::ScopeId::Invalid();
    if (!sdf_scope_path.empty()) {
      const auto it = design->scope_by_path.find(std::string(sdf_scope_path));
      if (it != design->scope_by_path.end()) {
        sc = it->second;
      }
    }
    auto st = kernel.AnnotateSdfString(sdf_inline, "inline.sdf", sc);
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

constexpr std::string_view kDffRstUdpSv = R"sv(
`timescale 1ns/1ns
primitive dff_rst_pulse_udp (q, clk, d, rst_n);
  output q; reg q; input clk, d, rst_n;
  initial q = 1'b0;
  table
    ?    ?   0 : ? : 0;
    (01) 0   1 : ? : 0;
    (01) 1   1 : ? : 1;
    (?0) ?   1 : ? : -;
    ?   (??) 1 : ? : -;
    ?    ?  (01): ? : -;
  endtable
endprimitive
)sv";

constexpr std::string_view kDffNotifUdpSv = R"sv(
`timescale 1ns/1ns
primitive dff_notif_udp (q, clk, d, notif);
  output q; reg q; input clk, d, notif;
  initial q = 1'b0;
  table
    (01) 0 ? : ? : 0;
    (01) 1 ? : ? : 1;
    (?0) ? ? : ? : -;
    ? (??) ? : ? : -;
    ?  ?   * : ? : x;
  endtable
endprimitive
)sv";

#define EXPECT_HAS(out_obj, substr) \
  EXPECT_NE((out_obj).res.stdout_text.find(substr), std::string::npos) << (out_obj).res.stdout_text

bool HasDiag(const std::vector<svpp::ir::SdfDiagnostic>& diags, svpp::ir::SdfDiagKind kind,
             std::string_view port = {}) {
  for (const auto& d : diags) {
    if (d.kind == kind && (port.empty() || d.port_name == port)) {
      return true;
    }
  }
  return false;
}

// =============================================================================
// Feature 4: pulse_reject_error_ondetect (GLS-30.4-PULSE-REJECT-ERROR) x 4 Classes
// =============================================================================

TEST(SvppGlsSdfPulseWaiverTest, CombIopathInterconnectPulseRejectErrorOnDetect) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module buf_pulse_ondetect (input wire a, output wire y);
  buf u0 (y, a);
  specify
    pulsestyle_ondetect y;
    specparam PATHPULSE$ = (3, 7);
    (a => y) = (10, 10);
  endspecify
endmodule

module top;
  logic a = 1'b0;
  wire y;
  buf_pulse_ondetect u0 (.a(a), .y(y));

  initial begin #20;
    // 1. Sub-reject glitch (width=2 < 3): silently suppressed, y stays 0!
    a = 1'b1;
    #2 a = 1'b0;
    #10;
    $display("REJ y=%b", y);
    #10;
    // 2. Reject..Error pulse (width=5 in [3, 7)): on-detect drives X IMMEDIATELY at t=47!
    a = 1'b1;    // t=42 -> scheduled y=1 at t=52
    #5 a = 1'b0; // t=47 -> detected! on-detect immediately drives y=x at t=47!
    #1;          // t=48 (BEFORE scheduled t=52!)
    $display("ERR_IMMED y=%b", y);
    #12;         // t=60 (after recovery at t=57)
    $display("ERR_RECOV y=%b", y);
    // 3. Clean wide pulse (width=8 >= 7): propagates cleanly as 1!
    a = 1'b1;    // t=60 -> y=1 at t=70
    #8 a = 1'b0; // t=68 -> y=0 at t=78
    #4;          // t=72 -> y should be 1!
    $display("CLEAN_HI y=%b", y);
    #10;
    $display("CLEAN_LO y=%b", y);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_HAS(out, "REJ y=0");
  EXPECT_HAS(out, "ERR_IMMED y=x");
  EXPECT_HAS(out, "ERR_RECOV y=0");
  EXPECT_HAS(out, "CLEAN_HI y=1");
  EXPECT_HAS(out, "CLEAN_LO y=0");
  EXPECT_GE(out.stats.pulses_rejected, 1u);
  EXPECT_GE(out.stats.pulse_errors_ondetect, 1u);
}

TEST(SvppGlsSdfPulseWaiverTest, SeqFlopUdpPulseRejectErrorOnDetect) {
  const std::string kSv = std::string(kDffRstUdpSv) + R"sv(
module seq_dff_pulse (input wire clk, input wire d, input wire rst_n, output wire q);
  wire q_int;
  dff_rst_pulse_udp u0 (q_int, clk, d, rst_n);
  buf u1 (q, q_int);
  specify
    pulsestyle_ondetect q;
    specparam PATHPULSE$ = (3, 7);
    (posedge clk => (q +: d)) = (10, 10);
    (negedge rst_n => (q +: 1'b0)) = (10, 10);
  endspecify
endmodule

module top;
  logic clk = 0, d = 1, rst_n = 1;
  wire q;
  seq_dff_pulse u_ff (.clk(clk), .d(d), .rst_n(rst_n), .q(q));

  initial begin #10;
    // Clock sets q_int=1 at t=10 -> scheduled q=1 at t=20; rst_n=0 at t=15 (width=5 in [3,7))
    // causes immediate on-detect X at t=15!
    clk = 1'b1;
    #5 rst_n = 1'b0;
    #1;
    $display("SEQ_ONDETECT q=%b", q);
    #15;
    $display("SEQ_SETTLED q=%b", q);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_HAS(out, "SEQ_ONDETECT q=x");
  EXPECT_HAS(out, "SEQ_SETTLED q=0");
  EXPECT_GE(out.stats.pulse_errors_ondetect, 1u);
}

TEST(SvppGlsSdfPulseWaiverTest, Cdc2ffSyncPulseRejectErrorOnDetect) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module cdc_pulse_buf (input wire a, output wire y);
  buf u0 (y, a);
  specify
    pulsestyle_ondetect y;
    specparam PATHPULSE$ = (3, 7);
    (a => y) = (10, 10);
  endspecify
endmodule

module cdc_stage_ff (input wire clk, input wire d, output reg q);
  initial q = 1'b0;
  always @(posedge clk) q <= d;
endmodule

module top;
  logic clk = 0, async_in = 0;
  wire filt_d, q1, q2;
  cdc_pulse_buf u_filt (.a(async_in), .y(filt_d));
  cdc_stage_ff u_sync_ff1 (.clk(clk), .d(filt_d), .q(q1));
  cdc_stage_ff u_sync_ff2 (.clk(clk), .d(q1), .q(q2));

  initial begin #10;
    // Sub-reject glitch (width=2 < 3) suppressed before stage1 flop!
    async_in = 1'b1;
    #2 async_in = 1'b0;
    #10 clk = 1'b1;
    #2 clk = 1'b0;
    $display("CDC_REJ filt=%b q1=%b", filt_d, q1);
    // Reject..Error pulse (width=5 in [3,7)) drives immediate X into stage1!
    #10 async_in = 1'b1;
    #5 async_in = 1'b0;
    #1 clk = 1'b1;
    #1;
    $display("CDC_ERR filt=%b q1=%b", filt_d, q1);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_HAS(out, "CDC_REJ filt=0 q1=0");
  EXPECT_HAS(out, "CDC_ERR filt=x q1=x");
  EXPECT_GE(out.stats.pulses_rejected, 1u);
  EXPECT_GE(out.stats.pulse_errors_ondetect, 1u);
}

TEST(SvppGlsSdfPulseWaiverTest, SramMacroWrapperPulseRejectErrorOnDetect) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module sram_pulse_macro (input wire oe, input wire [7:0] din, output wire [7:0] rdata);
  assign rdata = oe ? din : 8'h00;
  specify
    pulsestyle_ondetect rdata;
    specparam PATHPULSE$ = (3, 7);
    (oe => rdata) = (10, 10);
  endspecify
endmodule

module top;
  logic oe = 0;
  logic [7:0] din = 8'hC3;
  wire [7:0] rdata;
  sram_pulse_macro u_sram (.oe(oe), .din(din), .rdata(rdata));

  initial begin #10;
    // Sub-reject OE glitch (width=2 < 3): suppressed!
    oe = 1'b1;
    #2 oe = 1'b0;
    #12;
    $display("SRAM_REJ rdata=%h", rdata);
    // Error-band OE pulse (width=5 in [3, 7)): immediate X!
    oe = 1'b1;
    #5 oe = 1'b0;
    #1;
    $display("SRAM_ONDETECT rdata=%h", rdata);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_HAS(out, "SRAM_REJ rdata=00");
  EXPECT_HAS(out, "SRAM_ONDETECT rdata=xx");
}

// =============================================================================
// Feature 5: pulse_transport_onevent (GLS-30.4-PULSE-REJECT-ERROR) x 4 Classes
// =============================================================================

TEST(SvppGlsSdfPulseWaiverTest, CombIopathInterconnectPulseTransportOnEvent) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module buf_onevent (input wire a, output wire y);
  buf u0 (y, a);
  specify
    pulsestyle_onevent y;
    specparam PATHPULSE$ = (3, 7);
    (a => y) = (10, 10);
  endspecify
endmodule

module buf_transport (input wire a, output wire y);
  buf u0 (y, a);
  specify
    specparam PATHPULSE$ = (0, 0);
    (a => y) = (10, 10);
  endspecify
endmodule

module top;
  logic a = 1'b0;
  wire y_oe, y_tr;
  buf_onevent u_oe (.a(a), .y(y_oe));
  buf_transport u_tr (.a(a), .y(y_tr));

  initial begin #20;
    // Pulse width=5 in [3, 7):
    //   y_oe (on-event): STILL 0 at t=26 (detect+1), goes X at t=30 (scheduled event!), recovers 0 at t=35.
    //   y_tr (transport): passes cleanly 1 at t=30..34, 0 at t=35!
    a = 1'b1;    // t=20
    #5 a = 1'b0; // t=25
    #1;          // t=26
    $display("T26 oe=%b tr=%b", y_oe, y_tr);
    #6;          // t=32 (inside [30, 35))
    $display("T32 oe=%b tr=%b", y_oe, y_tr);
    #5;          // t=37 (after 35)
    $display("T37 oe=%b tr=%b", y_oe, y_tr);
    // Narrow 1ns pulse through transport mode: passes cleanly!
    a = 1'b1;    // t=37 -> y_tr=1 at t=47
    #1 a = 1'b0; // t=38 -> y_tr=0 at t=48
    #9;          // t=47
    $display("T47_NARROW tr=%b", y_tr);
    #2;          // t=49
    $display("T49_NARROW tr=%b", y_tr);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_HAS(out, "T26 oe=0 tr=0");
  EXPECT_HAS(out, "T32 oe=x tr=1");
  EXPECT_HAS(out, "T37 oe=0 tr=0");
  EXPECT_HAS(out, "T47_NARROW tr=1");
  EXPECT_HAS(out, "T49_NARROW tr=0");
  EXPECT_GE(out.stats.pulse_errors_onevent, 1u);
  EXPECT_GE(out.stats.pulses_transport_passed, 1u);
}

TEST(SvppGlsSdfPulseWaiverTest, SeqFlopUdpPulseTransportOnEvent) {
  const std::string kSv = std::string(kDffRstUdpSv) + R"sv(
module seq_dff_oe (input wire clk, input wire d, input wire rst_n, output wire q);
  wire q_int;
  dff_rst_pulse_udp u0 (q_int, clk, d, rst_n);
  buf u1 (q, q_int);
  specify
    pulsestyle_onevent q;
    specparam PATHPULSE$ = (3, 7);
    (posedge clk => (q +: d)) = (10, 10);
    (negedge rst_n => (q +: 1'b0)) = (10, 10);
  endspecify
endmodule

module top;
  logic clk = 0, d = 1, rst_n = 1;
  wire q;
  seq_dff_oe u_ff (.clk(clk), .d(d), .rst_n(rst_n), .q(q));

  initial begin
    #10 clk = 1'b1;  // t=10 -> scheduled q=1 at t=20
    #5 rst_n = 1'b0; // t=15 -> width=5 in [3, 7)
    #1;              // t=16 -> on-event: still 0!
    $display("SEQ_T16 q=%b", q);
    #6;              // t=22 -> on-event: X during [20, 25)!
    $display("SEQ_T22 q=%b", q);
    #6;              // t=28 -> recovered 0!
    $display("SEQ_T28 q=%b", q);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_HAS(out, "SEQ_T16 q=0");
  EXPECT_HAS(out, "SEQ_T22 q=x");
  EXPECT_HAS(out, "SEQ_T28 q=0");
}

TEST(SvppGlsSdfPulseWaiverTest, Cdc2ffSyncPulseTransportOnEvent) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module cdc_buf_path (input wire a, output wire y);
  buf u0 (y, a);
  specify (a => y) = (10, 10); endspecify
endmodule

module top;
  logic a = 0;
  wire y;
  cdc_buf_path u_cdc_path (.a(a), .y(y));

  initial begin
    #10 a = 1'b1;
    #2 a = 1'b0;
    #9; // t=21 (inside [20, 22))
    $display("CDC_TR_T21 y=%b", y);
    #3; // t=24
    $display("CDC_TR_T24 y=%b", y);
    $finish;
  end
endmodule
)sv";

  svpp::sim::SimOptions opts;
  opts.plusargs.push_back("transport_path_delays");
  auto out = RunGls(kSv, opts);
  EXPECT_HAS(out, "CDC_TR_T21 y=1");
  EXPECT_HAS(out, "CDC_TR_T24 y=0");
  EXPECT_GE(out.stats.pulses_transport_passed, 1u);
}

TEST(SvppGlsSdfPulseWaiverTest, SramMacroWrapperPulseTransportOnEvent) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module sram_oe_path (input wire oe, input wire [7:0] din, output wire [7:0] rdata);
  assign rdata = oe ? din : 8'h00;
  specify
    pulsestyle_onevent rdata;
    specparam PATHPULSE$ = (3, 7);
    (oe => rdata) = (10, 10);
  endspecify
endmodule

module top;
  logic oe = 0;
  logic [7:0] din = 8'h5A;
  wire [7:0] rdata;
  sram_oe_path u_sram (.oe(oe), .din(din), .rdata(rdata));

  initial begin
    #10 oe = 1'b1;
    #5 oe = 1'b0;
    #1; // t=16: on-event still 00
    $display("SRAM_OE_T16 rdata=%h", rdata);
    #6; // t=22: on-event xx during [20, 25)
    $display("SRAM_OE_T22 rdata=%h", rdata);
    #6; // t=28: recovered 00
    $display("SRAM_OE_T28 rdata=%h", rdata);
    $finish;
  end
endmodule
)sv";

  auto out = RunGls(kSv);
  EXPECT_HAS(out, "SRAM_OE_T16 rdata=00");
  EXPECT_HAS(out, "SRAM_OE_T22 rdata=xx");
  EXPECT_HAS(out, "SRAM_OE_T28 rdata=00");
}

// =============================================================================
// Feature 6: sdf_min_typ_max_corners (GLS-SDF-MIN-TYP-MAX-DELAY) x 4 Cell Classes
// =============================================================================

TEST(SvppGlsSdfPulseWaiverTest, CombIopathInterconnectSdfMinTypMaxCorners) {
  constexpr std::string_view kSdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0") (DESIGN "top") (DIVIDER /) (TIMESCALE 1ns)
  (CELL (CELLTYPE "top") (INSTANCE)
    (DELAY (ABSOLUTE
        (INTERCONNECT u1/y u2/a (1:2:4))
    ))
  )
  (CELL (CELLTYPE "buf_leaf") (INSTANCE u1)
    (DELAY (ABSOLUTE
        (IOPATH a y (2:4:6))
    ))
  )
  (CELL (CELLTYPE "buf_leaf") (INSTANCE u2)
    (DELAY (ABSOLUTE
        (PORT a (1:2:3))
        (IOPATH a y (2:3:5))
      )
      (INCREMENT
        (IOPATH a y (1:1:2))
    ))
  )
)
)sdf";

  ScopedTempFile sdf_file("svpp_gls_comb_mtm.sdf", kSdf);

  // Expected total delay from `in_a` -> `out_y`:
  //   u1.IOPATH + INTERCONNECT(u1/y -> u2/a) + u2.PORT(a) + (u2.IOPATH + u2.INC)
  //   MIN: 2 + 1 + 1 + (2 + 1) = 7ns
  //   TYP: 4 + 2 + 2 + (3 + 1) = 12ns
  //   MAX: 6 + 4 + 3 + (5 + 2) = 20ns
  //   UNIT: 1 + 1 + 1 = 3ns (u1.y=1, u2.a=1, u2.y=1)
  //   ZERO / +nospecify: 0ns
  const std::string sv = std::string(R"sv(
`timescale 1ns/1ns
module buf_leaf (input wire a, output wire y);
  buf u0 (y, a);
  specify (a => y) = (1, 1); endspecify
endmodule

module top;
  logic in_a = 1'b0;
  wire mid, out_y;
  buf_leaf u1 (.a(in_a), .y(mid));
  buf_leaf u2 (.a(mid), .y(out_y));

  always @(posedge out_y) begin
    $display("ARRIVED=%0t", $time);
  end

  initial begin
    $sdf_annotate(")sv") +
                         sdf_file.path.string() + R"sv(", top);
    #10 in_a = 1'b1;
    #40 $finish;
  end
endmodule
)sv";

  auto run_with_plusarg = [&](std::string pa) {
    svpp::sim::SimOptions opts;
    opts.plusargs.push_back(std::move(pa));
    return RunGls(sv, std::move(opts));
  };

  auto r_min = run_with_plusarg("mindelays");
  EXPECT_HAS(r_min, "ARRIVED=17");
  EXPECT_GE(r_min.stats.sdf_interconnects_annotated, 1u);
  EXPECT_GE(r_min.stats.sdf_ports_annotated, 1u);
  EXPECT_GE(r_min.stats.sdf_iopaths_annotated, 2u);

  auto r_typ = run_with_plusarg("typdelays");
  EXPECT_HAS(r_typ, "ARRIVED=22");

  auto r_max = run_with_plusarg("maxdelays");
  EXPECT_HAS(r_max, "ARRIVED=30");

  auto r_zero = run_with_plusarg("delay_mode_zero");
  EXPECT_HAS(r_zero, "ARRIVED=10");

  auto r_nospec = run_with_plusarg("nospecify");
  EXPECT_HAS(r_nospec, "ARRIVED=10");

  auto r_unit = run_with_plusarg("delay_mode_unit");
  EXPECT_HAS(r_unit, "ARRIVED=13");
}

TEST(SvppGlsSdfPulseWaiverTest, SeqFlopUdpSdfMinTypMaxCornersAndNoTimingChecks) {
  constexpr std::string_view kSdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0") (TIMESCALE 1ns)
  (CELL (CELLTYPE "dff_sdf_cell") (INSTANCE u_ff)
    (DELAY (ABSOLUTE
        (IOPATH (posedge clk) q (2:5:9) (2:5:9))
      )
    )
    (TIMINGCHECK
      (SETUPHOLD d (posedge clk) (2:4:8) (1:2:4))
    )
  )
)
)sdf";

  ScopedTempFile sdf_file("svpp_gls_seq_mtm.sdf", kSdf);

  const std::string sv = std::string(kDffNotifUdpSv) + R"sv(
module dff_sdf_cell (input wire clk, input wire d, output wire q);
  reg notif = 1'b0;
  wire q_int;
  dff_notif_udp u0 (q_int, clk, d, notif);
  buf u1 (q, q_int);
  specify
    (posedge clk => (q +: d)) = (1, 1);
    $setuphold(posedge clk, d, 1, 1, notif);
  endspecify
endmodule

module top;
  logic clk = 0, d = 0;
  wire q;
  dff_sdf_cell u_ff (.clk(clk), .d(d), .q(q));

  always @(q) begin
    if ($time > 0) $display("Q_CHANGE t=%0t q=%b", $time, q);
  end

  initial begin
    $sdf_annotate(")sv" + sdf_file.path.string() +
                         R"sv(", top);
    // Setup margin = 5ns (passes MIN=2 and TYP=4, FAILS MAX=8!)
    #15 d = 1'b1;
    #5  clk = 1'b1; // t=20 -> MIN arrives@22 q=1, TYP arrives@25 q=1, MAX violates -> q=x@29!
    #20 $finish;
  end
endmodule
)sv";

  svpp::sim::SimOptions o_min;
  o_min.plusargs = {"mindelays"};
  auto r_min = RunGls(sv, o_min);
  EXPECT_HAS(r_min, "Q_CHANGE t=22 q=1");
  EXPECT_EQ(r_min.stats.timing_violations, 0u);

  svpp::sim::SimOptions o_typ;
  o_typ.plusargs = {"typdelays"};
  auto r_typ = RunGls(sv, o_typ);
  EXPECT_HAS(r_typ, "Q_CHANGE t=25 q=1");
  EXPECT_EQ(r_typ.stats.timing_violations, 0u);

  svpp::sim::SimOptions o_max;
  o_max.plusargs = {"maxdelays"};
  auto r_max = RunGls(sv, o_max);
  EXPECT_HAS(r_max, "Q_CHANGE t=29 q=x");
  EXPECT_GE(r_max.stats.timing_violations, 1u);

  // `+notimingchecks` suppresses the MAX setup violation -> q=1 cleanly at t=29!
  svpp::sim::SimOptions o_notchk;
  o_notchk.plusargs = {"maxdelays", "notimingchecks"};
  auto r_notchk = RunGls(sv, o_notchk);
  EXPECT_HAS(r_notchk, "Q_CHANGE t=29 q=1");
  EXPECT_EQ(r_notchk.stats.timing_violations, 0u);
}

TEST(SvppGlsSdfPulseWaiverTest, Cdc2ffSyncSdfMinTypMaxCorners) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module cdc_ff_mtm (input wire clk, input wire d, output reg q);
  initial q = 1'b0;
  always @(posedge clk) q <= d;
  specify
    (posedge clk => (q +: d)) = (1, 1);
  endspecify
endmodule

module top;
  logic clk = 0, async_d = 0;
  wire q1, q2;
  cdc_ff_mtm u_sync_ff1 (.clk(clk), .d(async_d), .q(q1));
  cdc_ff_mtm u_sync_ff2 (.clk(clk), .d(q1), .q(q2));

  always @(posedge q1) $display("Q1_T=%0t", $time);
  always @(posedge q2) $display("Q2_T=%0t", $time);

  initial begin
    #10 async_d = 1'b1;
    #10 clk = 1'b1; // t=20
    #10 clk = 1'b0;
    #10 clk = 1'b1; // t=40
    #20 $finish;
  end
endmodule
)sv";

  constexpr std::string_view kSdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0") (DIVIDER /) (TIMESCALE 1ns)
  (CELL (CELLTYPE "top") (INSTANCE)
    (DELAY (ABSOLUTE (INTERCONNECT u_sync_ff1/q u_sync_ff2/d (1:2:4))))
  )
  (CELL (CELLTYPE "cdc_ff_mtm") (INSTANCE u_sync_ff1)
    (DELAY (ABSOLUTE (IOPATH (posedge clk) q (2:4:7))))
  )
  (CELL (CELLTYPE "cdc_ff_mtm") (INSTANCE u_sync_ff2)
    (DELAY (ABSOLUTE (IOPATH (posedge clk) q (2:4:7))))
  )
)
)sdf";

  svpp::sim::SimOptions o_min;
  o_min.gls.corner = svpp::ir::MtmCorner::kMin;
  auto r_min = RunGls(kSv, o_min, kSdf);
  EXPECT_HAS(r_min, "Q1_T=22");
  EXPECT_HAS(r_min, "Q2_T=42");

  svpp::sim::SimOptions o_max;
  o_max.gls.corner = svpp::ir::MtmCorner::kMax;
  auto r_max = RunGls(kSv, o_max, kSdf);
  EXPECT_HAS(r_max, "Q1_T=27");
  EXPECT_HAS(r_max, "Q2_T=47");
}

TEST(SvppGlsSdfPulseWaiverTest, SramMacroWrapperSdfMinTypMaxCorners) {
  constexpr std::string_view kSdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0") (TIMESCALE 100ps)
  (CELL (CELLTYPE "sram_mtm_macro") (INSTANCE u_sram)
    (DELAY (ABSOLUTE
        (IOPATH (posedge clk) rdata (20:50:80) (20:50:80))
    ))
  )
)
)sdf";

  ScopedTempFile sdf_file("svpp_gls_sram_mtm.sdf", kSdf);

  // SDF timescale 100ps: 20*100ps = 2ns (MIN), 50*100ps = 5ns (TYP), 80*100ps = 8ns (MAX).
  const std::string sv = std::string(R"sv(
`timescale 1ns/100ps
module sram_mtm_macro (input wire clk, input wire [7:0] wdata, output reg [7:0] rdata);
  initial rdata = 8'h00;
  always @(posedge clk) rdata <= wdata;
  specify
    (posedge clk => (rdata +: wdata)) = (1, 1);
  endspecify
endmodule

module top;
  logic clk = 0;
  logic [7:0] wdata = 8'hAB;
  wire [7:0] rdata;
  sram_mtm_macro u_sram (.clk(clk), .wdata(wdata), .rdata(rdata));

  always @(rdata) begin
    if ($time > 0) $display("SRAM_OUT t=%0t data=%h", $time, rdata);
  end

  initial begin
    $sdf_annotate(")sv") +
                         sdf_file.path.string() + R"sv(", top, "", "", "MAXIMUM");
    #10 clk = 1'b1; // t=10ns -> 100 ticks -> MAX 8ns = 80 ticks -> arrives at t=18ns!
    #20 $finish;
  end
endmodule
)sv";

  auto out = RunGls(sv);
  EXPECT_HAS(out, "SRAM_OUT t=18 data=ab");
}

// =============================================================================
// Feature 7: cdc_sync_tfile_waiver (GLS-CDC-TFILE-WAIVERS) x 4 Cell Classes
// =============================================================================

TEST(SvppGlsSdfPulseWaiverTest, Cdc2ffSyncTfileWaiverStage1WaivedStage2Active) {
  const std::string kSv = std::string(kDffNotifUdpSv) + R"sv(
module sync_ff_cell (input wire clk, input wire d, output wire q);
  reg notif = 1'b0;
  wire q_int;
  dff_notif_udp u0 (q_int, clk, d, notif);
  buf u1 (q, q_int);
  specify
    (posedge clk => (q +: d)) = (1, 1);
    $setuphold(posedge clk, d, 4, 2, notif);
  endspecify
endmodule

module cdc_2ff_sync (input wire dst_clk, input wire stage2_clk, input wire async_d, output wire stage1_q, output wire stage2_q);
  sync_ff_cell u_sync_ff1 (.clk(dst_clk), .d(async_d), .q(stage1_q));
  sync_ff_cell u_sync_ff2 (.clk(stage2_clk), .d(stage1_q), .q(stage2_q));
endmodule

module top;
  logic dst_clk = 0, stage2_clk = 0, async_d = 0;
  wire q1, q2;
  cdc_2ff_sync u_cdc (.dst_clk(dst_clk), .stage2_clk(stage2_clk), .async_d(async_d), .stage1_q(q1), .stage2_q(q2));

  initial begin
    // 1. Stage-1 async crossing violates setup (async_d@19, dst_clk@20 -> margin=1 < 4).
    //    Stage 1 is WAIVED via tfile -> q1 captures 1 cleanly (NO X)!
    #19 async_d = 1'b1;
    #1  dst_clk = 1'b1; // t=20 -> q1 becomes 1 at t=21!
    #2;                 // t=22
    // 2. Stage-2 clock arrives at t=22 (only 1ns after q1@21 -> setup violation < 4!).
    //    Stage 2 is NOT waived -> stage2 notifier toggles and drives q2 = x!
    stage2_clk = 1'b1;
    #4;
    $display("CDC_WAIVER q1=%b q2=%b", q1, q2);
    $finish;
  end
endmodule
)sv";

  // Test 1: `PATH ... { tcheck_off; }` loaded via `+tfile=<path>` plusarg!
  ScopedTempFile tfile1("svpp_gls_cdc_off.tfile",
                        "// Waive 1st stage CDC synchronizer flop only\n"
                        "PATH top.u_cdc.u_sync_ff1 { tcheck_off; }\n");
  svpp::sim::SimOptions opts1;
  opts1.plusargs.push_back("tfile=" + tfile1.path.string());
  auto out1 = RunGls(kSv, opts1);
  EXPECT_HAS(out1, "CDC_WAIVER q1=1 q2=x");
  EXPECT_GE(out1.stats.waived_checks, 1u);
  EXPECT_EQ(out1.stats.timing_violations, 1u);  // Only stage 2 reported!
  ASSERT_EQ(out1.violations.size(), 1u);
  EXPECT_EQ(out1.violations[0].instance_path, "top.u_cdc.u_sync_ff2");

  // Test 2: `INSTANCE ... no_notifier` via `SimOptions::gls.inline_tfiles`!
  //   Stage 1 logs violation with `notifier_suppressed=true` and does NOT inject X;
  //   Stage 2 toggles notifier and injects X!
  svpp::sim::SimOptions opts2;
  opts2.gls.inline_tfiles.push_back("INSTANCE top.u_cdc.u_sync_ff1 no_notifier\n");
  auto out2 = RunGls(kSv, opts2);
  EXPECT_HAS(out2, "CDC_WAIVER q1=1 q2=x");
  EXPECT_GE(out2.stats.waived_notifiers, 1u);
  EXPECT_EQ(out2.stats.notifier_toggles, 1u);  // Only stage 2 toggled!
}

TEST(SvppGlsSdfPulseWaiverTest, CombIopathInterconnectTfileWaiver) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module comb_tchk_cell (input wire en, input wire a, output reg y);
  reg notif = 1'b0;
  initial y = 1'b0;
  always @(en or a) y = en & a;
  always @(notif) y = 1'bx;
  specify $width(posedge en, 6, 0, notif); endspecify
endmodule

module top;
  logic en = 0, a = 1;
  wire y_waived, y_active;
  comb_tchk_cell u_comb_waived (.en(en), .a(a), .y(y_waived));
  comb_tchk_cell u_comb_active (.en(en), .a(a), .y(y_active));

  initial begin
    #10 en = 1'b1;
    #2  en = 1'b0; // width=2 < 6 -> violation on active, waived on waived!
    #2;
    $display("COMB_WAIVER waived=%b active=%b", y_waived, y_active);
    $finish;
  end
endmodule
)sv";

  svpp::sim::SimOptions opts;
  opts.gls.inline_tfiles.push_back("PATH top.u_comb_waived { tcheck_off; }\n");
  auto out = RunGls(kSv, opts);
  EXPECT_HAS(out, "COMB_WAIVER waived=0 active=x");
  EXPECT_EQ(out.stats.timing_violations, 1u);
}

TEST(SvppGlsSdfPulseWaiverTest, SeqFlopUdpTfileWaiver) {
  const std::string kSv = std::string(kDffNotifUdpSv) + R"sv(
module dff_w_cell (input wire clk, input wire d, output wire q);
  reg notif = 1'b0;
  wire q_int;
  dff_notif_udp u0 (q_int, clk, d, notif);
  buf u1 (q, q_int);
  specify $setuphold(posedge clk, d, 5, 2, notif); endspecify
endmodule

module top;
  logic clk = 0, d = 0;
  wire q_waived, q_checked;
  dff_w_cell u_ff_waived (.clk(clk), .d(d), .q(q_waived));
  dff_w_cell u_ff_checked (.clk(clk), .d(d), .q(q_checked));

  initial begin
    #18 d = 1'b1;
    #2  clk = 1'b1; // margin=2 < 5
    #5;
    $display("SEQ_WAIVER waived=%b checked=%b", q_waived, q_checked);
    $finish;
  end
endmodule
)sv";

  svpp::sim::SimOptions opts;
  opts.gls.inline_tfiles.push_back("INSTANCE top.u_ff_waived disable_tcheck\n");
  auto out = RunGls(kSv, opts);
  EXPECT_HAS(out, "SEQ_WAIVER waived=1 checked=x");
}

TEST(SvppGlsSdfPulseWaiverTest, SramMacroWrapperTfileWaiver) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module sram_w_macro (input wire clk, input wire [7:0] wdata, output reg [7:0] rdata);
  reg notif = 1'b0;
  initial rdata = 8'h00;
  always @(posedge clk) rdata <= wdata;
  always @(notif) rdata <= 8'hxx;
  specify $setuphold(posedge clk, wdata, 5, 2, notif); endspecify
endmodule

module top;
  logic clk = 0;
  logic [7:0] wdata = 8'h00;
  wire [7:0] r_waived, r_active;
  sram_w_macro u_sram_waived (.clk(clk), .wdata(wdata), .rdata(r_waived));
  sram_w_macro u_sram_active (.clk(clk), .wdata(wdata), .rdata(r_active));

  initial begin
    #18 wdata = 8'hD4;
    #2  clk = 1'b1; // setup margin=2 < 5
    #5;
    $display("SRAM_WAIVER waived=%h active=%h", r_waived, r_active);
    $finish;
  end
endmodule
)sv";

  // Wildcard waive all sram instances, then re-enable `u_sram_active` with `tcheck_on`!
  svpp::sim::SimOptions opts;
  opts.gls.inline_tfiles.push_back(
      "PATH top.u_sram_* { tcheck_off; }\n"
      "PATH top.u_sram_active { tcheck_on; }\n");
  auto out = RunGls(kSv, opts);
  EXPECT_HAS(out, "SRAM_WAIVER waived=d4 active=xx");
  EXPECT_EQ(out.stats.timing_violations, 1u);
}

// =============================================================================
// Feature 8: sdf_hier_escaped_diag (GLS-SDF-HIER-DIAG) x 4 Cell Classes
// =============================================================================

TEST(SvppGlsSdfPulseWaiverTest, CombIopathInterconnectSdfHierEscapedDiag) {
  constexpr std::string_view kSdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0") (DIVIDER /) (TIMESCALE 1ns)
  (CELL (CELLTYPE "comb_sub") (INSTANCE)
    (DELAY (ABSOLUTE
        (INTERCONNECT u_bus\[0\]/y u_bus\[1\]/a (3:3:3))
    ))
  )
  (CELL (CELLTYPE "buf_esc") (INSTANCE u_bus\[0\])
    (DELAY (ABSOLUTE (IOPATH a y (2:2:2))))
  )
  (CELL (CELLTYPE "buf_esc") (INSTANCE u_bus\[1\])
    (DELAY (ABSOLUTE
        (IOPATH a y (4:4:4))
        (IOPATH missing_in y (1:1:1))
    ))
  )
  (CELL (CELLTYPE "wrong_celltype") (INSTANCE u_bus\[0\])
    (DELAY (ABSOLUTE (IOPATH a y (1:1:1))))
  )
  (CELL (CELLTYPE "buf_esc") (INSTANCE u_ghost_inst)
    (DELAY (ABSOLUTE (IOPATH a y (1:1:1))))
  )
)
)sdf";

  ScopedTempFile sdf_file("svpp_gls_comb_hier.sdf", kSdf);

  const std::string sv = std::string(R"sv(
`timescale 1ns/1ns
module buf_esc (input wire a, output wire y);
  buf u0 (y, a);
  specify (a => y) = (1, 1); endspecify
endmodule

module comb_sub (input wire in_a, output wire out_y);
  wire mid;
  buf_esc \u_bus[0] (.a(in_a), .y(mid));
  buf_esc \u_bus[1] (.a(mid), .y(out_y));
endmodule

module top;
  logic in_a = 1'b0;
  wire out_y;
  comb_sub u_sub (.in_a(in_a), .out_y(out_y));

  always @(posedge out_y) $display("ESC_COMB_ARR=%0t", $time);

  initial begin
    // Relative scope annotation via `$sdf_annotate` 2nd arg `u_sub`!
    $sdf_annotate(")sv") +
                         sdf_file.path.string() + R"sv(", u_sub);
    // Total delay = 2 (u_bus[0]) + 3 (interconnect) + 4 (u_bus[1]) = 9ns -> arrives@19!
    #10 in_a = 1'b1;
    #25 $finish;
  end
endmodule
)sv";

  auto out = RunGls(sv);
  EXPECT_HAS(out, "ESC_COMB_ARR=19");

  EXPECT_TRUE(HasDiag(out.diagnostics, svpp::ir::SdfDiagKind::kUnannotatedCell));
  EXPECT_TRUE(HasDiag(out.diagnostics, svpp::ir::SdfDiagKind::kCelltypeMismatch));
  EXPECT_TRUE(HasDiag(out.diagnostics, svpp::ir::SdfDiagKind::kMissingPort));
}

TEST(SvppGlsSdfPulseWaiverTest, SeqFlopUdpSdfHierEscapedDiag) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module dff_esc_cell (input wire clk, input wire d, output reg q);
  reg notif = 1'b0;
  wire d_clk, d_d;
  initial q = 1'b0;
  always @(posedge d_clk) q <= d_d;
  always @(notif) q <= 1'bx;
  specify
    (posedge clk => (q +: d)) = (1, 1);
    $setuphold(posedge clk, d, 1, 1, notif, , , d_clk, d_d);
  endspecify
endmodule

module top;
  logic clk = 0, d = 1;
  wire q0, q1;
  dff_esc_cell \u_reg[0] (.clk(clk), .d(d), .q(q0));
  dff_esc_cell \u_reg[1] (.clk(clk), .d(d), .q(q1));

  always @(posedge q0) $display("REG0_T=%0t", $time);
  always @(posedge q1) $display("REG1_T=%0t", $time);

  initial begin
    #10 clk = 1'b1;
    #20 $finish;
  end
endmodule
)sv";

  // Dot DIVIDER + wildcard `(INSTANCE *)` annotates BOTH escaped flops, plus infeasible negative
  // limit diagnostic on `\u_reg[1]`!
  constexpr std::string_view kSdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0") (DIVIDER .) (TIMESCALE 1ns)
  (CELL (CELLTYPE "dff_esc_cell") (INSTANCE *)
    (DELAY (ABSOLUTE (IOPATH (posedge clk) q (5:5:5))))
  )
  (CELL (CELLTYPE "dff_esc_cell") (INSTANCE u_reg\[1\])
    (TIMINGCHECK
      (SETUPHOLD d (posedge clk) (-6:-6:-6) (2:2:2))
    )
  )
)
)sdf";

  auto out = RunGls(kSv, {}, kSdf);
  EXPECT_HAS(out, "REG0_T=15");
  EXPECT_HAS(out, "REG1_T=15");
  EXPECT_TRUE(HasDiag(out.diagnostics, svpp::ir::SdfDiagKind::kInfeasibleNegativeLimit));
}

TEST(SvppGlsSdfPulseWaiverTest, Cdc2ffSyncSdfHierEscapedDiag) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module cdc_esc_ff (input wire clk, input wire d, output reg q);
  initial q = 1'b0;
  always @(posedge clk) q <= d;
  specify
    (posedge clk => (q +: d)) = (1, 1);
  endspecify
endmodule

module cdc_wrap (input wire clk, input wire d, output wire q);
  wire s1;
  cdc_esc_ff \u_stage[0] (.clk(clk), .d(d), .q(s1));
  cdc_esc_ff \u_stage[1] (.clk(clk), .d(s1), .q(q));
endmodule

module top;
  logic clk = 0, d = 1;
  wire q;
  cdc_wrap u_cdc (.clk(clk), .d(d), .q(q));

  always @(posedge q) $display("CDC_ESC_Q=%0t", $time);

  initial begin
    #10 clk = 1'b1;
    #10 clk = 1'b0;
    #10 clk = 1'b1; // t=30 -> stage[1] annotated delay = 6ns -> q@36!
    #15 $finish;
  end
endmodule
)sv";

  constexpr std::string_view kSdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0") (DIVIDER /) (TIMESCALE 1ns)
  (CELL (CELLTYPE "cdc_esc_ff") (INSTANCE u_stage\[0\])
    (DELAY (ABSOLUTE (IOPATH (posedge clk) q (3:3:3))))
  )
  (CELL (CELLTYPE "cdc_esc_ff") (INSTANCE u_stage\[1\])
    (DELAY (ABSOLUTE
        (IOPATH (posedge clk) q (6:6:6))
        (PORT bogus_port (1:1:1))
    ))
  )
)
)sdf";

  auto out = RunGls(kSv, {}, kSdf, "top.u_cdc");
  EXPECT_HAS(out, "CDC_ESC_Q=36");
  EXPECT_TRUE(HasDiag(out.diagnostics, svpp::ir::SdfDiagKind::kMissingPort, "bogus_port"));
}

TEST(SvppGlsSdfPulseWaiverTest, SramMacroWrapperSdfHierEscapedDiag) {
  constexpr std::string_view kSdf = R"sdf(
(DELAYFILE
  (SDFVERSION "3.0") (DESIGN "top") (DIVIDER /) (TIMESCALE 1ns)
  (CELL (CELLTYPE "sram_esc_macro") (INSTANCE u_sub/u_sram_bank\[0\])
    (DELAY (ABSOLUTE
        (IOPATH (posedge clk) rdata (7:7:7))
        (IOPATH clk nonexistent_pin (1:1:1))
      )
    )
    (TIMINGCHECK
      (SETUPHOLD wdata (posedge clk) (-5:-5:-5) (2:2:2))
    )
  )
  (CELL (CELLTYPE "wrong_sram_type") (INSTANCE u_sub/u_sram_bank\[0\])
    (DELAY (ABSOLUTE (IOPATH (posedge clk) rdata (2:2:2))))
  )
  (CELL (CELLTYPE "sram_esc_macro") (INSTANCE u_sub/u_sram_bank\[99\])
    (DELAY (ABSOLUTE (IOPATH (posedge clk) rdata (2:2:2))))
  )
)
)sdf";

  ScopedTempFile sdf_file("svpp_gls_sram_hier_diag.sdf", kSdf);

  const std::string sv = std::string(R"sv(
`timescale 1ns/1ns
module sram_esc_macro (input wire clk, input wire [7:0] wdata, output reg [7:0] rdata);
  reg notif = 1'b0;
  wire d_clk;
  wire [7:0] d_wdata;
  initial rdata = 8'h00;
  always @(posedge d_clk) rdata <= d_wdata;
  always @(notif) rdata <= 8'hxx;
  specify
    (posedge clk => (rdata +: wdata)) = (1, 1);
    $setuphold(posedge clk, wdata, 1, 1, notif, , , d_clk, d_wdata);
  endspecify
endmodule

module mem_sub (input wire clk, input wire [7:0] wdata, output wire [7:0] rdata);
  sram_esc_macro \u_sram_bank[0] (.clk(clk), .wdata(wdata), .rdata(rdata));
endmodule

module top;
  logic clk = 0;
  logic [7:0] wdata = 8'hE1;
  wire [7:0] rdata;
  mem_sub u_sub (.clk(clk), .wdata(wdata), .rdata(rdata));

  always @(rdata) begin
    if ($time > 0) $display("SRAM_ESC_OUT t=%0t val=%h", $time, rdata);
  end

  initial begin
    $sdf_annotate(")sv") +
                         sdf_file.path.string() + R"sv(", top);
    #10 clk = 1'b1; // Annotated IOPATH=7ns -> arrives@17!
    #20 $finish;
  end
endmodule
)sv";

  auto out = RunGls(sv);
  EXPECT_HAS(out, "SRAM_ESC_OUT t=17 val=e1");

  EXPECT_TRUE(HasDiag(out.diagnostics, svpp::ir::SdfDiagKind::kUnannotatedCell));
  EXPECT_TRUE(HasDiag(out.diagnostics, svpp::ir::SdfDiagKind::kCelltypeMismatch));
  EXPECT_TRUE(HasDiag(out.diagnostics, svpp::ir::SdfDiagKind::kMissingPort));
  EXPECT_TRUE(HasDiag(out.diagnostics, svpp::ir::SdfDiagKind::kInfeasibleNegativeLimit));
}

}  // namespace
