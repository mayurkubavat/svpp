#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

struct XPropRunOut {
  svpp::sim::RunResult res;
  svpp::ir::SimDesign design;
};

XPropRunOut RunSv(std::string_view src, svpp::sim::XPropOptions xprop = {},
                  svpp::sim::BackendKind backend = svpp::sim::BackendKind::kCpuScalar) {
  auto design = svpp::frontend::CompileString("xprop_test.sv", std::string(src));
  EXPECT_TRUE(design.has_value()) << (design.has_value() ? "" : design.error().Format());
  if (!design.has_value()) {
    return {};
  }
  svpp::sim::RunOptions opts;
  opts.backend = backend;
  opts.threads = 4;
  opts.max_time = 100'000;
  opts.xprop = std::move(xprop);
  svpp::sim::Kernel kernel(*design, opts);
  auto r = kernel.Run();
  EXPECT_TRUE(r.has_value()) << (r.has_value() ? "" : r.error().Format());
  if (!r.has_value()) {
    return {};
  }
  return XPropRunOut{.res = std::move(*r), .design = std::move(*design)};
}

TEST(SvppXProp, IfElseCombinationalTMergeAndXMerge) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic sel;
  logic [1:0] wide_sel;
  logic [7:0] a, b, y_ifelse, y_hold, y_partial, y_wide;

  always_comb begin
    if (sel) y_ifelse = a; else y_ifelse = b;
    y_partial = 8'hF0;
    if (sel) y_partial[3:0] = 4'hA; else y_partial[3:0] = 4'h2;
    if (wide_sel) y_wide = 8'hAA; else y_wide = 8'h55;
  end

  initial begin
    y_hold = 8'h3C;
    sel = 1'bx;
    a = 8'h5A;
    b = 8'h52;
    wide_sel = 2'b1x;
    #1;
    if (sel) y_hold = 8'h38;
    #1;
    $display("IF=%b HOLD=%b PART=%b WIDE=%b", y_ifelse, y_hold, y_partial, y_wide);
    $finish;
  end
endmodule
)sv";

  auto off = RunSv(kSv, {.mode = svpp::sim::XPropMode::kOff});
  EXPECT_NE(off.res.stdout_text.find("IF=01010010 HOLD=00111100 PART=11110010 WIDE=10101010"),
            std::string::npos)
      << off.res.stdout_text;

  auto tm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kTMerge});
  EXPECT_NE(tm.res.stdout_text.find("IF=0101x010 HOLD=00111x00 PART=1111x010 WIDE=10101010"),
            std::string::npos)
      << tm.res.stdout_text;
  EXPECT_GT(tm.res.xprop_merges, 0u);

  auto xm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kXMerge});
  EXPECT_NE(xm.res.stdout_text.find("IF=xxxxxxxx HOLD=xxxxxxxx PART=1111xxxx WIDE=10101010"),
            std::string::npos)
      << xm.res.stdout_text;
}

TEST(SvppXProp, SequentialAlwaysFfNbaXProp) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 1'b0;
  logic en, sel;
  logic [7:0] d, a, b, q_en, q_mux;

  always_ff @(posedge clk) begin
    if (en) q_en <= d;
    if (sel) q_mux <= a; else q_mux <= b;
  end

  initial begin
    en = 1; sel = 1; d = 8'h55; a = 8'hA5; b = 8'hA0;
    #5 clk = 1; #5 clk = 0;
    en = 1'bx; d = 8'h5F;
    sel = 1'bx; a = 8'hA5; b = 8'hA1;
    #5 clk = 1; #1;
    $display("Q_EN=%b Q_MUX=%b", q_en, q_mux);
    $finish;
  end
endmodule
)sv";

  auto off = RunSv(kSv, {.mode = svpp::sim::XPropMode::kOff});
  EXPECT_NE(off.res.stdout_text.find("Q_EN=01010101 Q_MUX=10100001"), std::string::npos);

  auto tm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kTMerge});
  EXPECT_NE(tm.res.stdout_text.find("Q_EN=0101x1x1 Q_MUX=10100x01"), std::string::npos);

  auto xm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kXMerge});
  EXPECT_NE(xm.res.stdout_text.find("Q_EN=xxxxxxxx Q_MUX=xxxxxxxx"), std::string::npos);
}

TEST(SvppXProp, CaseCasezCasexInsideXProp) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic [1:0] sel;
  logic [3:0] req_def, req_amb, req_x, val_in;
  logic [7:0] y_full, y_agree;
  logic [3:0] y_casez_def, y_casez_amb, y_casex, y_inside;

  always_comb begin
    case (sel)
      2'b00: y_full = 8'h00;
      2'b01: y_full = 8'h01;
      2'b10: y_full = 8'hA4;
      2'b11: y_full = 8'hA6;
      default: y_full = 8'hFF;
    endcase
    case (sel)
      2'b00: y_agree = 8'h11;
      2'b01: y_agree = 8'h22;
      2'b10: y_agree = 8'h5A;
      2'b11: y_agree = 8'h5A;
      default: y_agree = 8'h00;
    endcase
    casez (req_def)
      4'b1???: y_casez_def = 4'b0011;
      default: y_casez_def = 4'b0000;
    endcase
    casez (req_amb)
      4'b1???: y_casez_amb = 4'b0011;
      4'b01??: y_casez_amb = 4'b0010;
      default: y_casez_amb = 4'b0000;
    endcase
    casex (req_x)
      4'b1000: y_casex = 4'b1010;
      4'b0000: y_casex = 4'b1000;
      default: y_casex = 4'b0000;
    endcase
    case (val_in) inside
      [4'd0:4'd4]: y_inside = 4'b1100;
      [4'd5:4'd7]: y_inside = 4'b1101;
      default:     y_inside = 4'b0000;
    endcase
  end

  initial begin
    sel = 2'b1x; req_def = 4'b10xx; req_amb = 4'bx100; req_x = 4'bx000; val_in = 4'b010x;
    #1;
    $display("FULL=%b AGREE=%b CZD=%b CZA=%b CX=%b IN=%b",
             y_full, y_agree, y_casez_def, y_casez_amb, y_casex, y_inside);
    $finish;
  end
endmodule
)sv";

  auto tm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kTMerge});
  EXPECT_NE(
      tm.res.stdout_text.find("FULL=101001x0 AGREE=01011010 CZD=0011 CZA=001x CX=10x0 IN=110x"),
      std::string::npos)
      << tm.res.stdout_text;

  auto xm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kXMerge});
  EXPECT_NE(
      xm.res.stdout_text.find("FULL=xxxxxxxx AGREE=xxxxxxxx CZD=0011 CZA=xxxx CX=xxxx IN=xxxx"),
      std::string::npos)
      << xm.res.stdout_text;
}

TEST(SvppXProp, UniquePriorityQualifiersAndViolations) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic a, b;
  logic [1:0] sel;
  logic [3:0] y1, y2, y3, y4;
  initial begin
    a = 1; b = 1;
    unique if (a) y1 = 4'h1; else if (b) y1 = 4'h2; else y1 = 4'h3;
    sel = 2'b11; y2 = 4'h9;
    priority case (sel) 2'b00: y2 = 4'h1; 2'b01: y2 = 4'h2; endcase
    y3 = 4'h5;
    unique0 case (sel) 2'b00: y3 = 4'h1; 2'b01: y3 = 4'h2; endcase
    sel = 2'b0x;
    unique case (sel)
      2'b00: y4 = 4'b1010;
      2'b01: y4 = 4'b1011;
      2'b10: y4 = 4'b0000;
      2'b11: y4 = 4'b0001;
    endcase
    #1;
    $display("Y=%h,%h,%h,%b", y1, y2, y3, y4);
    $finish;
  end
endmodule
)sv";

  auto tm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kTMerge});
  EXPECT_NE(tm.res.stdout_text.find("unique if overlap"), std::string::npos);
  EXPECT_NE(tm.res.stdout_text.find("priority case no-match"), std::string::npos);
  EXPECT_EQ(tm.res.stdout_text.find("unique0 case"), std::string::npos);
  EXPECT_NE(tm.res.stdout_text.find("Y=1,9,5,101x"), std::string::npos) << tm.res.stdout_text;
}

TEST(SvppXProp, TernaryContinuousAndProceduralXMerge) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic sel;
  wire [7:0] c_same = sel ? 8'h5A : 8'h5A;
  logic [7:0] p_same;
  always_comb p_same = sel ? 8'hA5 : 8'hA5;
  initial begin
    sel = 1'bx;
    #1;
    $display("C=%b P=%b", c_same, p_same);
    $finish;
  end
endmodule
)sv";

  auto tm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kTMerge});
  EXPECT_NE(tm.res.stdout_text.find("C=01011010 P=10100101"), std::string::npos);

  auto xm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kXMerge});
  EXPECT_NE(xm.res.stdout_text.find("C=xxxxxxxx P=xxxxxxxx"), std::string::npos);
}

TEST(SvppXProp, AmbiguousClockResetEdgesAndIeeeEdgeXZ) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 1'b0;
  logic sig_xz = 1'bx;
  logic [7:0] d_diff, d_same, q_diff, q_same;
  int edge_xz_cnt = 0;

  always_ff @(posedge clk) begin
    q_diff <= d_diff;
    q_same <= d_same;
  end
  always @(edge sig_xz) edge_xz_cnt = edge_xz_cnt + 1;

  initial begin
    d_diff = 8'h55; d_same = 8'hAA;
    #5 clk = 1; #5 clk = 0;
    #1 sig_xz = 1'bz; #1 sig_xz = 1'bx;
    d_diff = 8'h5A; d_same = 8'hAA;
    #5 clk = 1'bx; #1;
    $display("DIFF=%b SAME=%b XZ=%0d", q_diff, q_same, edge_xz_cnt);
    $finish;
  end
endmodule
)sv";

  auto off = RunSv(kSv, {.mode = svpp::sim::XPropMode::kOff});
  EXPECT_NE(off.res.stdout_text.find("DIFF=01011010 SAME=10101010 XZ=0"), std::string::npos);

  auto tm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kTMerge, .clock_edges = true});
  EXPECT_NE(tm.res.stdout_text.find("DIFF=0101xxxx SAME=10101010 XZ=0"), std::string::npos);

  auto xm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kXMerge, .clock_edges = true});
  EXPECT_NE(xm.res.stdout_text.find("DIFF=xxxxxxxx SAME=xxxxxxxx XZ=0"), std::string::npos);

  auto clk_off = RunSv(kSv, {.mode = svpp::sim::XPropMode::kTMerge, .clock_edges = false});
  EXPECT_NE(clk_off.res.stdout_text.find("DIFF=01011010 SAME=10101010 XZ=0"), std::string::npos);
}

TEST(SvppXProp, IndexedSliceAndArrayUnknownWrites) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 1'b0;
  logic [2:0] idx_part;
  logic [1:0] addr_hi;
  logic [7:0] v_blk, v_psel;
  logic [7:0] mem [0:3];

  always @(posedge clk) mem[addr_hi] <= 8'hA5;

  initial begin
    idx_part = 3'b0x0;
    addr_hi  = 2'b1x;
    v_blk = 8'b0000_0001;
    v_psel = 8'b0000_0000;
    mem[0] = 8'h11; mem[1] = 8'h22; mem[2] = 8'hA5; mem[3] = 8'hA1;
    #1;
    v_blk[idx_part] = 1'b1;
    v_psel[idx_part +: 2] = 2'b10;
    #4 clk = 1'b1; #1;
    $display("V=%b P=%b M0=%b M1=%b M2=%b M3=%b", v_blk, v_psel, mem[0], mem[1], mem[2], mem[3]);
    $finish;
  end
endmodule
)sv";

  auto tm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kTMerge});
  EXPECT_NE(tm.res.stdout_text.find(
                "V=00000x01 P=0000x0x0 M0=00010001 M1=00100010 M2=10100101 M3=10100x01"),
            std::string::npos)
      << tm.res.stdout_text;

  auto xm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kXMerge});
  EXPECT_NE(xm.res.stdout_text.find(
                "V=00000x0x P=0000xxxx M0=00010001 M1=00100010 M2=xxxxxxxx M3=xxxxxxxx"),
            std::string::npos)
      << xm.res.stdout_text;
}

TEST(SvppXProp, LoopsAndLatchXProp) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic en, cond_x;
  logic [3:0] lim_x, cnt_x;
  logic [7:0] d, q_latch, y_for, y_while, y_rep;

  always_latch begin
    if (en) q_latch = d;
  end

  initial begin
    en = 1; d = 8'h5A; #1;
    en = 1'bx; d = 8'h52;
    cond_x = 1'bx; lim_x = 4'b01x0; cnt_x = 4'b001x;
    y_for = 8'h50; y_while = 8'hA0; y_rep = 8'h30;
    #1;
    for (int i = 0; i < lim_x; i++) y_for = 8'h55;
    while (cond_x) y_while = 8'hA5;
    repeat (cnt_x) y_rep = 8'h33;
    #1;
    $display("L=%b F=%b W=%b R=%b", q_latch, y_for, y_while, y_rep);
    $finish;
  end
endmodule
)sv";

  auto tm = RunSv(kSv, {.mode = svpp::sim::XPropMode::kTMerge});
  EXPECT_NE(tm.res.stdout_text.find("L=0101x010 F=01010x0x W=10100x0x R=001100xx"),
            std::string::npos)
      << tm.res.stdout_text;
}

TEST(SvppXProp, TwoStateBoundaryWarningAndCounter) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic [7:0] src4;
  bit   [7:0] dst2;
  initial begin
    src4 = 8'b1010_xx01;
    #1;
    dst2 = src4;
    #1;
    $display("DST2=%b", dst2);
    $finish;
  end
endmodule
)sv";

  auto w = RunSv(kSv, {.mode = svpp::sim::XPropMode::kTMerge, .warn_two_state = true});
  EXPECT_NE(w.res.stdout_text.find("XPROP-2STATE"), std::string::npos);
  EXPECT_NE(w.res.stdout_text.find("DST2=10100001"), std::string::npos);
  EXPECT_GT(w.res.xprop_2state_losses, 0u);
}

TEST(SvppXProp, StructPartialWriteSvaAndXOriginProvenance) {
  constexpr std::string_view kSv = R"sv(
module top;
  typedef struct packed {
    logic [3:0] tag;
    logic [3:0] payload;
  } pkt_t;

  logic sel;
  pkt_t pkt;
  always_comb begin
    pkt.tag = 4'hA;
    pkt.payload = 4'h0;
    if (sel) pkt.payload = 4'h6;
    else     pkt.payload = 4'h2;
  end
  initial begin
    sel = 1'bx;
    #5;
    $display("TAG=%b PAYLOAD=%b", pkt.tag, pkt.payload);
    $finish;
  end
endmodule
)sv";

  auto design = svpp::frontend::CompileString("xorigin_xprop.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value());
  svpp::wavedb::WaveDb db;
  svpp::wavedb::WaveDbRecorder rec(db, *design);
  svpp::sim::RunOptions opts;
  opts.xprop.mode = svpp::sim::XPropMode::kXMerge;
  svpp::sim::Kernel kernel(*design, opts);
  rec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&rec);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value());
  EXPECT_NE(res->stdout_text.find("TAG=1010 PAYLOAD=xxxx"), std::string::npos);

  const auto pkt_ev = db.FindXOrigin("top.pkt", res->end_time, 4);
  EXPECT_TRUE(pkt_ev.x_origin_signal.has_value());
  bool saw_xprop_branch = false;
  for (const auto& node : pkt_ev.cone) {
    for (const auto& br : node.branches) {
      if (br.kind.find("xprop") != std::string::npos) {
        saw_xprop_branch = true;
      }
    }
  }
  EXPECT_TRUE(saw_xprop_branch);
}

TEST(SvppXProp, ScopeModuleExcludeAndParallelParity) {
  constexpr std::string_view kSv = R"sv(
module dut_blk(input logic sel, input logic [7:0] a, input logic [7:0] b, output logic [7:0] y);
  always_comb if (sel) y = a; else y = b;
endmodule
module tb_blk(input logic sel, input logic [7:0] a, input logic [7:0] b, output logic [7:0] y);
  always_comb if (sel) y = a; else y = b;
endmodule
module top;
  logic sel;
  logic [7:0] a, b, ya, yb, ytb;
  dut_blk u_dut_a(.sel(sel), .a(a), .b(b), .y(ya));
  dut_blk u_dut_b(.sel(sel), .a(a), .b(b), .y(yb));
  tb_blk  u_tb   (.sel(sel), .a(a), .b(b), .y(ytb));
  initial begin
    sel = 1'bx; a = 8'h5A; b = 8'h52;
    #1;
    $display("A=%b B=%b TB=%b", ya, yb, ytb);
    $finish;
  end
endmodule
)sv";

  svpp::sim::XPropOptions by_scope{.mode = svpp::sim::XPropMode::kTMerge,
                                   .scopes = {"top.u_dut_a"}};
  auto r_sc = RunSv(kSv, by_scope, svpp::sim::BackendKind::kCpuScalar);
  auto r_par = RunSv(kSv, by_scope, svpp::sim::BackendKind::kCpuParallel);
  EXPECT_NE(r_sc.res.stdout_text.find("A=0101x010 B=01010010 TB=01010010"), std::string::npos);
  EXPECT_EQ(r_sc.res.stdout_text, r_par.res.stdout_text);

  svpp::sim::XPropOptions by_mod{.mode = svpp::sim::XPropMode::kTMerge, .modules = {"dut_blk"}};
  auto r_mod = RunSv(kSv, by_mod, svpp::sim::BackendKind::kCpuParallel);
  EXPECT_NE(r_mod.res.stdout_text.find("A=0101x010 B=0101x010 TB=01010010"), std::string::npos);

  svpp::sim::XPropOptions by_excl{.mode = svpp::sim::XPropMode::kTMerge, .exclude = {"top.u_tb"}};
  auto r_excl = RunSv(kSv, by_excl, svpp::sim::BackendKind::kCpuParallel);
  EXPECT_NE(r_excl.res.stdout_text.find("A=0101x010 B=0101x010 TB=01010010"), std::string::npos);
}

TEST(SvppXProp, TmergeCasezExhaustiveWithMoreThanEightUnknownSelectorBits) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic [9:0] s10;
  logic y_agree1, y_agree0, y_conflict, y_prio10;

  always_comb begin
    casez (s10)
      10'b0?????????: y_agree1 = 1'b1;
      10'b1?????????: y_agree1 = 1'b1;
      default:        y_agree1 = 1'b0;
    endcase

    casez (s10)
      10'b0?????????: y_agree0 = 1'b0;
      10'b1?????????: y_agree0 = 1'b0;
      default:        y_agree0 = 1'b1;
    endcase

    casez (s10)
      10'b0?????????: y_conflict = 1'b0;
      10'b1?????????: y_conflict = 1'b1;
      default:        y_conflict = 1'b0;
    endcase

    // 10-bit priority-encoded exhaustive tree (all 10 unknown bits are care bits).
    casez (s10)
      10'b1?????????: y_prio10 = 1'b1;
      10'b01????????: y_prio10 = 1'b1;
      10'b001???????: y_prio10 = 1'b1;
      10'b0001??????: y_prio10 = 1'b1;
      10'b00001?????: y_prio10 = 1'b1;
      10'b000001????: y_prio10 = 1'b1;
      10'b0000001???: y_prio10 = 1'b1;
      10'b00000001??: y_prio10 = 1'b1;
      10'b000000001?: y_prio10 = 1'b1;
      10'b000000000?: y_prio10 = 1'b1;
      default:        y_prio10 = 1'b0;
    endcase
  end

  initial begin
    s10 = 10'bxxxxxxxxxx;
    #1;
    $display("TM10 %b%b%b%b", y_agree1, y_agree0, y_conflict, y_prio10);
    $finish;
  end
endmodule
)sv";

  svpp::sim::XPropOptions tmerge{.mode = svpp::sim::XPropMode::kTMerge};
  auto r_sc = RunSv(kSv, tmerge, svpp::sim::BackendKind::kCpuScalar);
  auto r_par = RunSv(kSv, tmerge, svpp::sim::BackendKind::kCpuParallel);
  EXPECT_NE(r_sc.res.stdout_text.find("TM10 10x1"), std::string::npos) << r_sc.res.stdout_text;
  EXPECT_EQ(r_sc.res.stdout_text, r_par.res.stdout_text);
}

}  // namespace
