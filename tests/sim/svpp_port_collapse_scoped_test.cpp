// =============================================================================
// svpp_port_collapse_scoped_test.cpp — Instance-scoped force/XMR port-collapse
// exclusion verification (Issue 7).
// =============================================================================

#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::frontend::CompileOptions;
using svpp::frontend::CompileString;
using svpp::sim::Kernel;

std::string RunAndCapture(const svpp::ir::SimDesign& design) {
  Kernel k(design);
  auto res = k.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().message);
  return res.has_value() ? res->stdout_text : std::string{};
}

TEST(SvppPortCollapseScopedTest, ForceScopedPreservesTargetCollapsesSiblings) {
  constexpr std::string_view kSv = R"sv(
module cnt_leaf(
  input  logic       clk,
  input  logic       rst_n,
  output logic [7:0] q
);
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      q <= 8'd0;
    end else begin
      q <= q + 8'd1;
    end
  end
endmodule

module tb;
  logic       clk = 1'b0;
  logic       rst_n = 1'b0;
  logic [7:0] q_target;
  logic [7:0] q_other [0:7];

  always #5 clk = ~clk;

  cnt_leaf u_target(.clk(clk), .rst_n(rst_n), .q(q_target));

  for (genvar i = 0; i < 8; i++) begin : gen_other
    logic [7:0] q_lane;
    cnt_leaf u_other(.clk(clk), .rst_n(rst_n), .q(q_lane));
    assign q_other[i] = q_lane;
  end

  initial begin
    #3 rst_n = 1'b1;
    #20;
    $display("PRE:tgt=%0d:o0=%0d:o7=%0d", q_target, q_other[0], q_other[7]);
    force tb.u_target.clk = 1'b0;
    #30;
    $display("FORCED:tgt=%0d:o0=%0d:o7=%0d", q_target, q_other[0], q_other[7]);
    release tb.u_target.clk;
    #20;
    $display("REL:tgt=%0d:o0=%0d:o7=%0d", q_target, q_other[0], q_other[7]);
    $finish;
  end
endmodule
)sv";

  auto col = CompileString("scoped_force_clk.sv", std::string(kSv));
  ASSERT_TRUE(col.has_value()) << col.error().message;

  CompileOptions pre_opts;
  pre_opts.preserve_port_signals = true;
  auto pre = CompileString("scoped_force_clk_pre.sv", std::string(kSv), pre_opts);
  ASSERT_TRUE(pre.has_value()) << pre.error().message;

  // Targeted port `tb.u_target.clk` MUST remain a distinct signal so force is isolated.
  EXPECT_FALSE(col->FindSignalAlias("tb.u_target.clk").has_value());

  // All 8 sibling `clk` feedthrough ports MUST collapse onto `tb.clk` (even though `tb.clk = 1'b0`
  // has a decl initializer, `x -> 0` does not trigger `@(posedge clk)`). Meanwhile `rst_n` senses
  // `@(negedge rst_n)` on `logic rst_n = 1'b0`, so it stays uncollapsed to preserve the time-0
  // `x -> 0` async reset edge (IEEE 1800-2023 §6.8 / Table 9-2).
  const auto root_clk = col->FindSignal("tb.clk");
  ASSERT_TRUE(root_clk.has_value());
  EXPECT_FALSE(col->FindSignalAlias("tb.u_target.rst_n").has_value());
  EXPECT_TRUE(col->FindSignalAlias("tb.u_target.q").has_value());
  for (int i = 0; i < 8; ++i) {
    const std::string pfx = "tb.gen_other[" + std::to_string(i) + "].u_other.";
    EXPECT_TRUE(col->FindSignalAlias(pfx + "clk").has_value()) << pfx;
    EXPECT_EQ(col->FindSignal(pfx + "clk"), root_clk) << pfx;
    EXPECT_FALSE(col->FindSignalAlias(pfx + "rst_n").has_value()) << pfx;
  }

  // Signal count reduction matches collapsed alias count (all 8 sibling `clk` ports plus
  // `u_target.q` collapsed; `tb.u_target.clk` and time-0 negedge-reset `rst_n` ports preserved).
  EXPECT_GE(col->signal_aliases.size(), 9u);
  EXPECT_EQ(col->signals.size() + col->signal_aliases.size(), pre->signals.size());
  EXPECT_TRUE(pre->signal_aliases.empty());

  const std::string out_col = RunAndCapture(*col);
  const std::string out_pre = RunAndCapture(*pre);
  EXPECT_EQ(out_col, out_pre);
  EXPECT_NE(out_col.find("PRE:tgt=2:o0=2:o7=2"), std::string::npos) << out_col;
  EXPECT_NE(out_col.find("FORCED:tgt=2:o0=5:o7=5"), std::string::npos) << out_col;
  EXPECT_NE(out_col.find("REL:tgt=4:o0=7:o7=7"), std::string::npos) << out_col;
}

TEST(SvppPortCollapseScopedTest, PackedStructXmrForcePreservesTargetCollapsesSibling) {
  constexpr std::string_view kSv = R"sv(
typedef struct packed {
  logic [3:0] hi;
  logic [3:0] lo;
} pkt_t;

module pkt_pass(
  input  pkt_t pkt_in,
  output pkt_t pkt_out
);
  assign pkt_out = pkt_in;
endmodule

module tb;
  pkt_t shared_pkt;
  pkt_t out_target;
  pkt_t out_other;

  pkt_pass u_target(.pkt_in(shared_pkt), .pkt_out(out_target));
  pkt_pass u_other (.pkt_in(shared_pkt), .pkt_out(out_other));

  initial begin
    shared_pkt = '{hi: 4'h1, lo: 4'h2};
    #5;
    $display("PRE:sh=%h%h:t=%h%h:o=%h%h", shared_pkt.hi, shared_pkt.lo,
             out_target.hi, out_target.lo, out_other.hi, out_other.lo);
    force tb.u_target.pkt_in.hi = 4'hF;
    #5;
    $display("FORCED:sh=%h%h:t=%h%h:o=%h%h", shared_pkt.hi, shared_pkt.lo,
             out_target.hi, out_target.lo, out_other.hi, out_other.lo);
    shared_pkt = '{hi: 4'h3, lo: 4'h4};
    #5;
    $display("CHANGED:sh=%h%h:t=%h%h:o=%h%h", shared_pkt.hi, shared_pkt.lo,
             out_target.hi, out_target.lo, out_other.hi, out_other.lo);
    release tb.u_target.pkt_in.hi;
    #5;
    $display("REL:sh=%h%h:t=%h%h:o=%h%h", shared_pkt.hi, shared_pkt.lo,
             out_target.hi, out_target.lo, out_other.hi, out_other.lo);
    $finish;
  end
endmodule
)sv";

  auto col = CompileString("scoped_force_struct.sv", std::string(kSv));
  ASSERT_TRUE(col.has_value()) << col.error().message;

  CompileOptions pre_opts;
  pre_opts.preserve_port_signals = true;
  auto pre = CompileString("scoped_force_struct_pre.sv", std::string(kSv), pre_opts);
  ASSERT_TRUE(pre.has_value()) << pre.error().message;

  // Deepest matching instance for `tb.u_target.pkt_in.hi` is `u_target`, excluding `(u_target,
  // pkt_in)`.
  EXPECT_FALSE(col->FindSignalAlias("tb.u_target.pkt_in").has_value());
  // Sibling `u_other.pkt_in` and both output ports still collapse cleanly.
  EXPECT_TRUE(col->FindSignalAlias("tb.u_other.pkt_in").has_value());
  EXPECT_TRUE(col->FindSignalAlias("tb.u_other.pkt_out").has_value());
  EXPECT_TRUE(col->FindSignalAlias("tb.u_target.pkt_out").has_value());
  EXPECT_EQ(col->signal_aliases.size(), 3u);
  EXPECT_EQ(col->signals.size() + 3u, pre->signals.size());

  const std::string out_col = RunAndCapture(*col);
  const std::string out_pre = RunAndCapture(*pre);
  EXPECT_EQ(out_col, out_pre);
  EXPECT_NE(out_col.find("PRE:sh=12:t=12:o=12"), std::string::npos) << out_col;
  EXPECT_NE(out_col.find("FORCED:sh=12:t=f2:o=12"), std::string::npos) << out_col;
  EXPECT_NE(out_col.find("CHANGED:sh=34:t=f4:o=34"), std::string::npos) << out_col;
  EXPECT_NE(out_col.find("REL:sh=34:t=34:o=34"), std::string::npos) << out_col;
}

TEST(SvppPortCollapseScopedTest, UpwardXmrWriteAndRootedForceInstanceScoped) {
  constexpr std::string_view kSv = R"sv(
module sink_var(
  input var logic [7:0] d_in,
  output    logic [7:0] d_out
);
  assign d_out = d_in;
endmodule

module upward_poker;
  initial begin
    #2;
    mid_mod.u_tgt.d_in = 8'hAA;
  end
endmodule

module mid_mod #(parameter bit HAS_POKER = 1'b0) (
  input  logic [7:0] bus_in,
  output logic [7:0] out_tgt,
  output logic [7:0] out_sib
);
  sink_var u_tgt(.d_in(bus_in), .d_out(out_tgt));
  sink_var u_sib(.d_in(bus_in), .d_out(out_sib));

  if (HAS_POKER) begin : g_poke
    upward_poker u_poke();
  end
endmodule

module tb;
  logic [7:0] src = 8'h11;
  logic [7:0] m0_tgt, m0_sib, m1_tgt, m1_sib;

  mid_mod #(.HAS_POKER(1'b1)) u_m0(.bus_in(src), .out_tgt(m0_tgt), .out_sib(m0_sib));
  mid_mod #(.HAS_POKER(1'b0)) u_m1(.bus_in(src), .out_tgt(m1_tgt), .out_sib(m1_sib));

  initial begin
    #1;
    force $root.tb.u_m1.u_sib.d_in = 8'hCC;
    #5;
    $display("UP:src=%h:m0=%h,%h:m1=%h,%h", src, m0_tgt, m0_sib, m1_tgt, m1_sib);
    release $root.tb.u_m1.u_sib.d_in;
    src = 8'h22;
    #5;
    $display("END:src=%h:m0=%h,%h:m1=%h,%h", src, m0_tgt, m0_sib, m1_tgt, m1_sib);
    $finish;
  end
endmodule
)sv";

  auto col = CompileString("scoped_upward_xmr.sv", std::string(kSv));
  ASSERT_TRUE(col.has_value()) << col.error().message;

  CompileOptions pre_opts;
  pre_opts.preserve_port_signals = true;
  auto pre = CompileString("scoped_upward_xmr_pre.sv", std::string(kSv), pre_opts);
  ASSERT_TRUE(pre.has_value()) << pre.error().message;

  // Upward §23.8 write from `u_m0.g_poke.u_poke` targets ONLY `u_m0.u_tgt.d_in`.
  EXPECT_FALSE(col->FindSignalAlias("tb.u_m0.u_tgt.d_in").has_value());
  // `$root` force targets ONLY `u_m1.u_sib.d_in`.
  EXPECT_FALSE(col->FindSignalAlias("tb.u_m1.u_sib.d_in").has_value());
  // Untargeted sibling & other-instance ports MUST still collapse.
  EXPECT_TRUE(col->FindSignalAlias("tb.u_m0.u_sib.d_in").has_value());
  EXPECT_TRUE(col->FindSignalAlias("tb.u_m1.u_tgt.d_in").has_value());
  EXPECT_LT(col->signals.size(), pre->signals.size());

  const std::string out_col = RunAndCapture(*col);
  const std::string out_pre = RunAndCapture(*pre);
  EXPECT_EQ(out_col, out_pre);
  EXPECT_NE(out_col.find("UP:src=11:m0=aa,11:m1=11,cc"), std::string::npos) << out_col;
  EXPECT_NE(out_col.find("END:src=22:m0=22,22:m1=22,22"), std::string::npos) << out_col;
}

TEST(SvppPortCollapseScopedTest, DynamicAndStaticGenerateArrayForceScoping) {
  constexpr std::string_view kSv = R"sv(
module pass_leaf(
  input  logic [7:0] d_in,
  output logic [7:0] d_out
);
  assign d_out = d_in;
endmodule

module tb;
  logic [7:0] shared_d = 8'h10;
  logic [7:0] dyn_out   [0:3];
  logic [7:0] clean_out [0:3];
  logic [7:0] stat_out  [0:3];

  for (genvar i = 0; i < 4; i++) begin : g_dyn
    logic [7:0] y;
    pass_leaf u_leaf(.d_in(shared_d), .d_out(y));
    assign dyn_out[i] = y;
  end

  for (genvar j = 0; j < 4; j++) begin : g_clean
    logic [7:0] y;
    pass_leaf u_leaf(.d_in(shared_d), .d_out(y));
    assign clean_out[j] = y;
  end

  for (genvar m = 0; m < 4; m++) begin : g_stat
    logic [7:0] y;
    pass_leaf u_leaf(.d_in(shared_d), .d_out(y));
    assign stat_out[m] = y;
  end

  // Genvar-indexed force wildcard-matches all `g_dyn[*].u_leaf` without touching `g_clean[*]`.
  for (genvar k = 0; k < 4; k++) begin : g_drv
    initial begin
      #2;
      force tb.g_dyn[k].u_leaf.d_in = 8'hA0 + 8'(k);
      #6;
      release tb.g_dyn[k].u_leaf.d_in;
    end
  end

  initial begin
    #2;
    force tb.g_stat[2].u_leaf.d_in = 8'hEE;
    #3;
    $display("MID:dyn=%h,%h,%h,%h:cln=%h,%h:st=%h,%h,%h,%h",
             dyn_out[0], dyn_out[1], dyn_out[2], dyn_out[3],
             clean_out[0], clean_out[3],
             stat_out[0], stat_out[1], stat_out[2], stat_out[3]);
    #5;
    release tb.g_stat[2].u_leaf.d_in;
    shared_d = 8'h55;
    #3;
    $display("END:dyn=%h,%h:cln=%h:st=%h,%h",
             dyn_out[0], dyn_out[3], clean_out[0], stat_out[0], stat_out[2]);
    $finish;
  end
endmodule
)sv";

  auto col = CompileString("scoped_gen_force.sv", std::string(kSv));
  ASSERT_TRUE(col.has_value()) << col.error().message;

  CompileOptions pre_opts;
  pre_opts.preserve_port_signals = true;
  auto pre = CompileString("scoped_gen_force_pre.sv", std::string(kSv), pre_opts);
  ASSERT_TRUE(pre.has_value()) << pre.error().message;

  // All 4 dynamic-index `g_dyn[0..3].u_leaf.d_in` MUST be preserved.
  for (int i = 0; i < 4; ++i) {
    EXPECT_FALSE(
        col->FindSignalAlias("tb.g_dyn[" + std::to_string(i) + "].u_leaf.d_in").has_value())
        << i;
  }
  // All 4 unrelated `g_clean[0..3].u_leaf.d_in` MUST collapse.
  for (int j = 0; j < 4; ++j) {
    EXPECT_TRUE(
        col->FindSignalAlias("tb.g_clean[" + std::to_string(j) + "].u_leaf.d_in").has_value())
        << j;
  }
  // Static-index `g_stat[2].u_leaf.d_in` preserved; siblings `0, 1, 3` MUST collapse.
  EXPECT_TRUE(col->FindSignalAlias("tb.g_stat[0].u_leaf.d_in").has_value());
  EXPECT_TRUE(col->FindSignalAlias("tb.g_stat[1].u_leaf.d_in").has_value());
  EXPECT_FALSE(col->FindSignalAlias("tb.g_stat[2].u_leaf.d_in").has_value());
  EXPECT_TRUE(col->FindSignalAlias("tb.g_stat[3].u_leaf.d_in").has_value());
  EXPECT_LT(col->signals.size(), pre->signals.size());

  const std::string out_col = RunAndCapture(*col);
  const std::string out_pre = RunAndCapture(*pre);
  EXPECT_EQ(out_col, out_pre);
  EXPECT_NE(out_col.find("MID:dyn=a0,a1,a2,a3:cln=10,10:st=10,10,ee,10"), std::string::npos)
      << out_col;
  EXPECT_NE(out_col.find("END:dyn=55,55:cln=55:st=55,55"), std::string::npos) << out_col;
}

TEST(SvppPortCollapseScopedTest, LocalScalarShadowingAncestorNameDoesNotSwallowForce) {
  constexpr std::string_view kSv = R"sv(
module sink_mod(
  input  logic [7:0] in_p,
  output logic [7:0] out_p
);
  assign out_p = in_p;
endmodule

module poker;
  initial begin
    #5;
    force u_a.in_p = 8'hFF;
    #10;
    release u_a.in_p;
  end
endmodule

module mid_wrap;
  // Local scalar shares target instance name `u_a`; plain scalars have no `.member` fields,
  // so upward resolution of `u_a.in_p` from `u_poke` MUST continue past `mid_wrap` to `tb.u_a.in_p`.
  logic u_a;
  initial u_a = 1'b0;
  poker u_poke();
endmodule

module tb;
  logic [7:0] shared_in = 8'h12;
  logic [7:0] out_a;
  logic [7:0] out_b;

  sink_mod u_a(.in_p(shared_in), .out_p(out_a));
  sink_mod u_b(.in_p(shared_in), .out_p(out_b));
  mid_wrap u_mid();

  initial begin
    #2;
    $display("PRE:sh=%h:a=%h:b=%h", shared_in, out_a, out_b);
    #6;
    $display("FORCED:sh=%h:a=%h:b=%h", shared_in, out_a, out_b);
    shared_in = 8'h34;
    #3;
    $display("CHANGED:sh=%h:a=%h:b=%h", shared_in, out_a, out_b);
    #6;
    $display("REL:sh=%h:a=%h:b=%h", shared_in, out_a, out_b);
    $finish;
  end
endmodule
)sv";

  auto col = CompileString("scoped_scalar_shadow.sv", std::string(kSv));
  ASSERT_TRUE(col.has_value()) << col.error().message;

  CompileOptions pre_opts;
  pre_opts.preserve_port_signals = true;
  auto pre = CompileString("scoped_scalar_shadow_pre.sv", std::string(kSv), pre_opts);
  ASSERT_TRUE(pre.has_value()) << pre.error().message;

  // `tb.u_a.in_p` MUST be preserved; untargeted sibling `tb.u_b.in_p` still collapses!
  EXPECT_FALSE(col->FindSignalAlias("tb.u_a.in_p").has_value());
  EXPECT_TRUE(col->FindSignalAlias("tb.u_b.in_p").has_value());

  const std::string out_col = RunAndCapture(*col);
  const std::string out_pre = RunAndCapture(*pre);
  EXPECT_EQ(out_col, out_pre);
  EXPECT_NE(out_col.find("PRE:sh=12:a=12:b=12"), std::string::npos) << out_col;
  EXPECT_NE(out_col.find("FORCED:sh=12:a=ff:b=12"), std::string::npos) << out_col;
  EXPECT_NE(out_col.find("CHANGED:sh=34:a=ff:b=34"), std::string::npos) << out_col;
  EXPECT_NE(out_col.find("REL:sh=34:a=34:b=34"), std::string::npos) << out_col;
}

TEST(SvppPortCollapseScopedTest, RepeatedModuleBlockLocalStructWritesScaleAndPreserveParity) {
  constexpr std::string_view kSv = R"sv(
typedef struct packed {
  logic [3:0] hi;
  logic [3:0] lo;
} pair_t;

module worker(
  input  logic [7:0] d_in,
  output logic [7:0] d_out
);
  always_comb begin
    pair_t tmp;
    tmp.hi = d_in[7:4];
    tmp.lo = d_in[3:0];
    tmp.hi = tmp.hi ^ 4'h5;
    d_out = {tmp.hi, tmp.lo};
  end
endmodule

module tb;
  logic [7:0] bus = 8'h3A;
  logic [7:0] outs [0:31];

  for (genvar i = 0; i < 32; i++) begin : g_w
    logic [7:0] y;
    worker u_w(.d_in(bus), .d_out(y));
    assign outs[i] = y;
  end

  initial begin
    #2;
    $display("W0=%h:W31=%h", outs[0], outs[31]);
    bus = 8'hC7;
    #2;
    $display("W0=%h:W31=%h", outs[0], outs[31]);
    $finish;
  end
endmodule
)sv";

  auto col = CompileString("scoped_block_struct_dedup.sv", std::string(kSv));
  ASSERT_TRUE(col.has_value()) << col.error().message;

  CompileOptions pre_opts;
  pre_opts.preserve_port_signals = true;
  auto pre = CompileString("scoped_block_struct_dedup_pre.sv", std::string(kSv), pre_opts);
  ASSERT_TRUE(pre.has_value()) << pre.error().message;

  for (int i = 0; i < 32; ++i) {
    EXPECT_TRUE(col->FindSignalAlias("tb.g_w[" + std::to_string(i) + "].u_w.d_in").has_value())
        << i;
  }
  EXPECT_LT(col->signals.size(), pre->signals.size());

  const std::string out_col = RunAndCapture(*col);
  const std::string out_pre = RunAndCapture(*pre);
  EXPECT_EQ(out_col, out_pre);
  EXPECT_NE(out_col.find("W0=6a:W31=6a"), std::string::npos) << out_col;
  EXPECT_NE(out_col.find("W0=97:W31=97"), std::string::npos) << out_col;
}

TEST(SvppPortCollapseScopedTest, CollapsedInoutRefAliasesAndBackdoorPrescanGuards) {
  // 1. Collapsed `inout` and `ref` ports emit SimSignalAlias metadata discoverable by uvm_hdl_*.
  constexpr std::string_view kAliasSv = R"sv(
module leaf(input logic [7:0] din, inout wire [7:0] io, ref logic [7:0] rsig, output logic [7:0] dout);
  always_comb dout = din ^ 8'h0F;
endmodule

module tb;
  import "DPI-C" function int uvm_hdl_check_path(string path);
  import "DPI-C" function int uvm_hdl_read(string path, output logic [1023:0] val);
  logic [7:0] shared_in = 8'h10;
  wire  [7:0] io_bus;
  logic [7:0] ref_bus = 8'h5A;
  logic [7:0] y0, y1;
  logic [1023:0] r0, r1;

  assign io_bus = 8'h33;

  leaf u0 (.din(shared_in), .io(io_bus), .rsig(ref_bus), .dout(y0));
  leaf u1 (.din(shared_in), .io(io_bus), .rsig(ref_bus), .dout(y1));

  initial begin
    #1;
    $display("CHK io=%0d ref=%0d r_io=%0d:%02h r_ref=%0d:%02h",
             uvm_hdl_check_path("tb.u0.io"), uvm_hdl_check_path("tb.u0.rsig"),
             uvm_hdl_read("tb.u0.io", r0), r0[7:0],
             uvm_hdl_read("tb.u0.rsig", r1), r1[7:0]);
    $finish;
  end
endmodule
)sv";
  auto col_alias = CompileString("collapsed_inout_ref_alias.sv", std::string(kAliasSv));
  ASSERT_TRUE(col_alias.has_value()) << col_alias.error().message;
  EXPECT_TRUE(col_alias->FindSignalAlias("tb.u0.io").has_value());
  EXPECT_TRUE(col_alias->FindSignalAlias("tb.u0.rsig").has_value());
  EXPECT_TRUE(col_alias->FindSignalAlias("tb.u0.din").has_value());
  const std::string out_alias = RunAndCapture(*col_alias);
  EXPECT_NE(out_alias.find("CHK io=1 ref=1 r_io=1:33 r_ref=1:5a"), std::string::npos) << out_alias;

  // 2. `uvm_hdl_release` / `uvm_hdl_release_and_read` and DPI C-alias imports disable collapsing.
  constexpr std::string_view kReleasePrescanSv = R"sv(
module lane(input logic [7:0] d, output logic [7:0] y);
  assign y = d;
endmodule
module tb;
  import "DPI-C" uvm_hdl_release = function int bd_rel(string path);
  logic [7:0] bus = 8'h21, y0, y1;
  lane u0(.d(bus), .y(y0));
  lane u1(.d(bus), .y(y1));
  initial begin
    #1;
    void'(bd_rel("tb.u0.d"));
    $display("REL y0=%02h y1=%02h", y0, y1);
    $finish;
  end
endmodule
)sv";
  auto rel_design = CompileString("uvm_hdl_release_prescan.sv", std::string(kReleasePrescanSv));
  ASSERT_TRUE(rel_design.has_value()) << rel_design.error().message;
  EXPECT_FALSE(rel_design->FindSignalAlias("tb.u0.d").has_value());
  EXPECT_TRUE(rel_design->FindSignal("tb.u0.d").has_value());

  // 3. Even if collapsed input alias exists, runtime uvm_hdl_deposit/force/release rejects writes
  //    to `is_input_port` aliases instead of corrupting the shared parent net.
  constexpr std::string_view kGuardSv = R"sv(
module lane(input logic [7:0] d, output logic [7:0] y);
  assign y = d;
endmodule
module tb;
  import "DPI-C" function int uvm_hdl_deposit(string path, input logic [1023:0] val);
  import "DPI-C" function int uvm_hdl_force(string path, input logic [1023:0] val);
  import "DPI-C" function int uvm_hdl_release(string path);
  logic [7:0] bus = 8'h11, y0, y1;
  lane u0(.d(bus), .y(y0));
  lane u1(.d(bus), .y(y1));
  initial begin
    #1;
    $display("GUARD dep=%0d frc=%0d rel=%0d bus=%02h y0=%02h y1=%02h",
             uvm_hdl_deposit("tb.u0.d", 1024'h77),
             uvm_hdl_force("tb.u0.d", 1024'h88),
             uvm_hdl_release("tb.u0.d"), bus, y0, y1);
    $finish;
  end
endmodule
)sv";
  auto guard_design = CompileString("uvm_hdl_input_alias_guard.sv", std::string(kGuardSv));
  ASSERT_TRUE(guard_design.has_value()) << guard_design.error().message;
  // Explicitly exercise the runtime guard by synthesizing a collapsed input alias on the design.
  svpp::ir::SimDesign& collapsed_copy = *guard_design;
  const auto bus_sig = collapsed_copy.FindSignal("tb.bus");
  const auto u0_scope = collapsed_copy.FindScope("tb.u0");
  ASSERT_TRUE(bus_sig.has_value() && u0_scope.has_value());
  const auto aidx = static_cast<uint32_t>(collapsed_copy.signal_aliases.size());
  collapsed_copy.signal_aliases.push_back(svpp::ir::SimSignalAlias{
      .scope = *u0_scope,
      .name = "d",
      .full_path = "tb.u0.d",
      .target = *bus_sig,
      .net_kind = svpp::NetKind::kVar,
      .is_port = true,
      .is_input_port = true,
      .is_inout = false,
  });
  collapsed_copy.InsertSignalAliasPath(aidx, /*overwrite=*/true);
  const std::string out_guard = RunAndCapture(collapsed_copy);
  EXPECT_NE(out_guard.find("GUARD dep=0 frc=0 rel=0 bus=11 y0=11 y1=11"), std::string::npos)
      << out_guard;
}

}  // namespace
