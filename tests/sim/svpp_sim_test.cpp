#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/parallel_wave_pool.hpp"

namespace svpp::sim {
namespace {

TEST(SimKernelTest, CounterNbaRegionsAndScalarParallelDeterminism) {
  const auto design = frontend::CompileString("counter.sv", R"(
module counter;
  logic clk = 0, rst = 1;
  logic [3:0] count = 0;
  wire  [3:0] plus1, plus2, xor_out;
  assign plus1 = count + 4'd1;
  assign plus2 = count + 4'd2;
  assign xor_out = plus1 ^ plus2;

  always #5 clk = ~clk;
  always_ff @(posedge clk) count <= rst ? 4'd0 : count + 4'd1;

  initial begin
    #12 rst = 0;
    repeat (5) @(posedge clk);
    #1 $display("t=%0t count=%0d xor=%0h", $time, count, xor_out);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel scalar_k(*design, RunOptions{.backend = BackendKind::kCpuScalar});
  const auto scalar_res = scalar_k.Run();
  ASSERT_TRUE(scalar_res.has_value()) << scalar_res.error().Format();
  EXPECT_EQ(scalar_res->stdout_text, "t=56 count=5 xor=1\n");
  EXPECT_EQ(scalar_res->end_time, 56u);

  Kernel par_k(*design, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
  const auto par_res = par_k.Run();
  ASSERT_TRUE(par_res.has_value()) << par_res.error().Format();
  EXPECT_EQ(par_res->stdout_text, scalar_res->stdout_text);
  EXPECT_EQ(par_res->end_time, scalar_res->end_time);
}

TEST(SimKernelTest, StratifiedActiveInactiveNbaAndPostponedRegions) {
  const auto design = frontend::CompileString("nba.sv", R"(
module nba;
  logic [7:0] a = 8'd10, b = 8'd20;
  initial begin
    $strobe("post a=%0d b=%0d", a, b);
    a <= b;
    b <= a;
    $display("act a=%0d b=%0d", a, b);
    #0 $display("inact a=%0d b=%0d", a, b);
    #1 $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  const auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "act a=10 b=20\n"
            "inact a=10 b=20\n"
            "post a=20 b=10\n");
}

TEST(SimKernelTest, WritesValidVcdWaveform) {
  const auto design = frontend::CompileString("vcd_test.sv", R"(
module vcd_test;
  logic clk = 0;
  logic [3:0] cnt = 0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 4'd1;
  initial begin
    #25 $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const std::filesystem::path vcd_path =
      std::filesystem::temp_directory_path() / "svpp_cpp_c2_test.vcd";
  std::filesystem::remove(vcd_path);

  Kernel k(*design, RunOptions{.vcd_path = vcd_path});
  const auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  ASSERT_TRUE(std::filesystem::exists(vcd_path));

  std::ifstream in(vcd_path);
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  EXPECT_NE(text.find("$scope module vcd_test $end"), std::string::npos);
  EXPECT_NE(text.find("$enddefinitions $end"), std::string::npos);
  EXPECT_NE(text.find("#5"), std::string::npos);
  std::filesystem::remove(vcd_path);
}

TEST(SimKernelTest, NetDeclAssignGenForArrayContAssignAndWidthFormat) {
  const auto design = frontend::CompileString("rtl_diff_reg.sv", R"(
module lane #(parameter int ID = 0) (
  input  logic [7:0] din,
  output logic [7:0] dout
);
  wire [7:0] shifted = din + ID[7:0];
  assign dout = shifted ^ 8'h0F;
endmodule

module rtl_diff_reg;
  logic [15:0] bus = 16'h0201;
  logic  [7:0] arr [0:1];
  logic  [7:0] mem [0:1];
  logic        idx = 1'b0;
  wire   [7:0] mem_rd = mem[idx];

  genvar g;
  generate
    for (g = 0; g < 2; g = g + 1) begin : gen_l
      wire [7:0] slice_g = bus[g * 8 +: 8];
      lane #(.ID(g + 1)) u_lane (
        .din(slice_g),
        .dout(arr[g])
      );
    end
  endgenerate

  initial begin
    #1;
    mem[0] <= 8'h5A;
    #1;
    $display("ARR=%02h_%02h MEM=%02h PAD=%04h", arr[1], arr[0], mem_rd, 16'h00EC);
    bus = 16'h1020;
    #1;
    $display("ARR2=%02h_%02h", arr[1], arr[0]);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel scalar_k(*design, RunOptions{.backend = BackendKind::kCpuScalar});
  const auto sres = scalar_k.Run();
  ASSERT_TRUE(sres.has_value()) << sres.error().Format();
  // lane 0: (0x01 + 1) ^ 0x0F = 0x0D; lane 1: (0x02 + 2) ^ 0x0F = 0x0B
  // bus=0x1020 -> lane 0: (0x20 + 1) ^ 0x0F = 0x2E; lane 1: (0x10 + 2) ^ 0x0F = 0x1D
  EXPECT_EQ(sres->stdout_text,
            "ARR=0b_0d MEM=5a PAD=00ec\n"
            "ARR2=1d_2e\n");

  Kernel par_k(*design, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
  const auto pres = par_k.Run();
  ASSERT_TRUE(pres.has_value()) << pres.error().Format();
  EXPECT_EQ(pres->stdout_text, sres->stdout_text);
}

TEST(SimKernelTest, ParallelCombFfSplittableBlockAndSboDeterminism) {
  std::string sv = R"(
module lane (
  input  logic        clk,
  input  logic        rst_n,
  input  logic [31:0] a,
  input  logic [31:0] b,
  output logic [31:0] y
);
  logic [31:0] t0, t1, t2;
  always_comb begin
    t0 = ((a ^ b) + (a << 2)) ^ 32'h9e3779b9;
    t1 = (t0 ^ (t0 >> 5)) + (a & b);
    t2 = (t1 ^ (b << 3)) + (t0 >> 1);
  end
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) y <= 32'd0;
    else        y <= y ^ t2;
  end
endmodule

module tb_par_multilane;
  logic clk = 0, rst_n = 0;
  always #5 clk = ~clk;
  logic [31:0] a [0:31];
  logic [31:0] b [0:31];
  logic [31:0] y [0:31];
  logic [15:0] wide_out;
  logic [255:0] wide_in = 256'h01234567_89abcdef_fedcba98_76543210_a5a55a5a_deadbeef_cafebabe_13579bdf;

  genvar g;
  generate
    for (g = 0; g < 32; g = g + 1) begin : u
      lane u_l(.clk(clk), .rst_n(rst_n), .a(a[g]), .b(b[g]), .y(y[g]));
    end
  endgenerate

  always @(*) begin
    wide_out[0]  = wide_in[0]  ^ wide_in[17] ^ wide_in[63] ^ wide_in[129] ^ wide_in[255];
    wide_out[1]  = wide_in[1]  ^ wide_in[18] ^ wide_in[64] ^ wide_in[130] ^ wide_in[254];
    wide_out[2]  = wide_in[2]  ^ wide_in[19] ^ wide_in[65] ^ wide_in[131] ^ wide_in[253];
    wide_out[3]  = wide_in[3]  ^ wide_in[20] ^ wide_in[66] ^ wide_in[132] ^ wide_in[252];
    wide_out[4]  = wide_in[4]  ^ wide_in[21] ^ wide_in[67] ^ wide_in[133] ^ wide_in[251];
    wide_out[5]  = wide_in[5]  ^ wide_in[22] ^ wide_in[68] ^ wide_in[134] ^ wide_in[250];
    wide_out[6]  = wide_in[6]  ^ wide_in[23] ^ wide_in[69] ^ wide_in[135] ^ wide_in[249];
    wide_out[7]  = wide_in[7]  ^ wide_in[24] ^ wide_in[70] ^ wide_in[136] ^ wide_in[248];
    wide_out[8]  = wide_in[8]  ^ wide_in[25] ^ wide_in[71] ^ wide_in[137] ^ wide_in[247];
    wide_out[9]  = wide_in[9]  ^ wide_in[26] ^ wide_in[72] ^ wide_in[138] ^ wide_in[246];
    wide_out[10] = wide_in[10] ^ wide_in[27] ^ wide_in[73] ^ wide_in[139] ^ wide_in[245];
    wide_out[11] = wide_in[11] ^ wide_in[28] ^ wide_in[74] ^ wide_in[140] ^ wide_in[244];
    wide_out[12] = wide_in[12] ^ wide_in[29] ^ wide_in[75] ^ wide_in[141] ^ wide_in[243];
    wide_out[13] = wide_in[13] ^ wide_in[30] ^ wide_in[76] ^ wide_in[142] ^ wide_in[242];
    wide_out[14] = wide_in[14] ^ wide_in[31] ^ wide_in[77] ^ wide_in[143] ^ wide_in[241];
    wide_out[15] = wide_in[15] ^ wide_in[32] ^ wide_in[78] ^ wide_in[144] ^ wide_in[240];
  end

  integer i, cyc;
  logic [31:0] acc;
  initial begin
    for (i = 0; i < 32; i = i + 1) begin
      a[i] = i * 32'h111 + 1;
      b[i] = i * 32'h223 + 3;
    end
    rst_n = 0;
    @(posedge clk);
    rst_n = 1;
    for (cyc = 0; cyc < 20; cyc = cyc + 1) begin
      @(negedge clk);
      wide_in = (wide_in << 3) ^ {8{32'h1357_2468 + cyc}};
      for (i = 0; i < 32; i = i + 1) begin
        a[i] = a[i] + 32'h17;
        b[i] = b[i] ^ (cyc + i);
      end
    end
    @(posedge clk);
    #1;
    acc = 32'd0;
    for (i = 0; i < 32; i = i + 1) acc = acc ^ y[i];
    $display("ACC=%08h WIDE=%04h", acc, wide_out);
    $finish;
  end
endmodule
)";
  const auto design = frontend::CompileString("par_multilane.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel sk(*design, RunOptions{.backend = BackendKind::kCpuScalar});
  const auto sres = sk.Run();
  ASSERT_TRUE(sres.has_value()) << sres.error().Format();
  EXPECT_NE(sres->stdout_text.find("ACC="), std::string::npos);

  Kernel pk(*design, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
  const auto pres = pk.Run();
  ASSERT_TRUE(pres.has_value()) << pres.error().Format();
  EXPECT_EQ(pres->stdout_text, sres->stdout_text);
  EXPECT_EQ(pk.State(), sk.State());
}

TEST(SimKernelTest, Logic4SboInlineToHeapAndStateBufferFastPaths) {
  // Inline SBO (<= 128 bits) and heap (> 128 bits) copy, move, sign-extend, shift, and ops.
  const Logic4 s8_neg = Logic4::FromI64(8, -5, true);
  const Logic4 s128 = s8_neg.Resize(128, true);
  const Logic4 s256 = s128.Resize(256, true);
  EXPECT_EQ(s128.Bit(127), Bit4::kOne);
  EXPECT_EQ(s256.Bit(255), Bit4::kOne);
  EXPECT_EQ(s256.Bit(0), Bit4::kOne);
  EXPECT_EQ(s256.Bit(2), Bit4::kZero);

  // Sign-extension of X and Z across inline -> heap boundary.
  Logic4 x5 = Logic4::Zero(5, true);
  x5.SetBit(4, Bit4::kX);
  const Logic4 x140 = x5.Resize(140, true);
  EXPECT_EQ(x140.Bit(3), Bit4::kZero);
  EXPECT_EQ(x140.Bit(4), Bit4::kX);
  EXPECT_EQ(x140.Bit(139), Bit4::kX);

  // Word-level shift across word and SBO boundaries.
  const Logic4 one160 = Logic4::FromU64(160, 1u, false);
  const Logic4 sh = one160.Shl(133);
  EXPECT_EQ(sh.Bit(133), Bit4::kOne);
  EXPECT_EQ(sh.Bit(132), Bit4::kZero);
  EXPECT_EQ(sh.Shr(133).ToU64(), std::optional<uint64_t>(1u));

  // StateBuffer::ReadEffectiveBit & DepositWithChange fast paths.
  StateBuffer sb;
  const SignalId s_wide = sb.AddSignal(256, false, true, Logic4::Zero(256));
  Logic4 val = Logic4::Zero(256);
  val.SetBit(200, Bit4::kOne);
  val.SetBit(201, Bit4::kX);
  Logic4 prev;
  Logic4 cur;
  const auto ch1 = sb.DepositWithChange(s_wide, val, prev, cur);
  ASSERT_TRUE(ch1.has_value());
  EXPECT_TRUE(*ch1);
  EXPECT_EQ(sb.ReadEffectiveBit(s_wide, 200), Bit4::kOne);
  EXPECT_EQ(sb.ReadEffectiveBit(s_wide, 201), Bit4::kX);
  EXPECT_EQ(sb.ReadEffectiveBit(s_wide, 300), Bit4::kX);
  const auto ch2 = sb.DepositWithChange(s_wide, val, prev, cur);
  ASSERT_TRUE(ch2.has_value());
  EXPECT_FALSE(*ch2);
}

TEST(SimKernelTest, ParallelWavePoolVaryingActiveWorkersStress) {
  detail::ParallelWavePool pool(4u);
  ASSERT_EQ(pool.ThreadCount(), 4u);

  constexpr std::array<uint32_t, 6> kPattern = {2u, 4u, 1u, 3u, 4u, 2u};
  constexpr uint32_t kIters = 3000u;

  for (uint32_t iter = 0u; iter < kIters; ++iter) {
    const uint32_t active = kPattern[iter % kPattern.size()];
    struct StackCtx {
      uint32_t expected_active = 0u;
      uint32_t magic = 0u;
      std::array<std::atomic<uint32_t>, 4> hits{};
    };
    StackCtx ctx;
    ctx.expected_active = active;
    ctx.magic = 0xA5A5'0000u ^ iter;

    auto work = [](void* raw, uint32_t worker_idx) {
      auto* c = static_cast<StackCtx*>(raw);
      EXPECT_LT(worker_idx, c->expected_active);
      EXPECT_EQ(c->magic & 0xFFFF'0000u, 0xA5A5'0000u);
      c->hits[worker_idx].fetch_add(1u, std::memory_order_relaxed);
    };

    pool.Dispatch(work, &ctx, active);

    for (uint32_t w = 0u; w < 4u; ++w) {
      const uint32_t expected_hits = (w < active) ? 1u : 0u;
      EXPECT_EQ(ctx.hits[w].load(std::memory_order_relaxed), expected_hits)
          << "iter=" << iter << " active=" << active << " worker=" << w;
    }
  }
}

TEST(SimKernelTest, ExplicitUnconnectedPortsWithWildcardInoutRefAndPositional) {
  const auto design = frontend::CompileString("unconn_ports.sv", R"(
interface plain_bus_if;
  logic [7:0] data;
endinterface

module leaf_ports (
  input  logic [7:0] a,
  output logic [7:0] b,
  inout  wire  [7:0] io,
  ref    int         r
);
  assign b = a + 8'h01;
  assign io = 8'h55;
  initial begin
    #1;
    r = 99;
  end
endmodule

module pos_leaf (
  input  logic [7:0] p0,
  input  logic [7:0] p1,
  output logic [7:0] p2,
  output logic [7:0] p3
);
  assign p2 = p0;
  assign p3 = p1 + 8'h10;
endmodule

module iface_leaf (
  plain_bus_if bus,
  input  logic [7:0] d,
  output logic [7:0] q
);
  assign q = d ^ 8'h0F;
endmodule

module parent_nomatch;
  // No parent signals match `a`, `b`, `io`, `r`, or `bus`; explicit `.port()` must not act as `.port`.
  leaf_ports u_unconn (.a(), .b(), .io(), .r());
  iface_leaf u_if_unconn (.bus(), .d(8'h33), .q());
endmodule

module top;
  logic [7:0] a = 8'h20;
  logic [7:0] b_before, b_after, pos_out;
  wire  [7:0] io;
  int         r = 7;

  assign io = 8'hAA;

  // `.port()` combined with `.*` in both orders: `io` and `r` remain unconnected.
  leaf_ports u_before (.io(), .r(), .b(b_before), .*);
  leaf_ports u_after  (.*, .io(), .r(), .b(b_after));
  pos_leaf   u_pos    (, a, , pos_out);
  parent_nomatch u_nm ();

  initial begin
    #5;
    $display("PORT_OK bb=%02h ba=%02h io=%02h r=%0d pos=%02h",
             b_before, b_after, io, r, pos_out);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  const auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "PORT_OK bb=21 ba=21 io=aa r=7 pos=30\n");

  // IEEE §23.3.2.4: `.*` without an explicit `.a()` must still fail when parent lacks `a`.
  const auto bad = frontend::CompileString(
      "wildcard_missing.sv", "module leaf(input a); endmodule module top; leaf u(.*); endmodule");
  EXPECT_FALSE(bad.has_value());
}

TEST(SimKernelTest, AliasOnMultiDimUnpackedArraysAndPackedSlices) {
  const auto design = frontend::CompileString("alias_md_array.sv", R"(
module top;
  wire [7:0] arr_a [2][2][3];
  wire [7:0] arr_b [4][2];
  wire [7:0] scalar_w;

  // Generate-loop alias on 3D/2D unpacked array elements.
  for (genvar gr = 0; gr < 1; ++gr) begin : g_row
    for (genvar gc = 2; gc < 3; ++gc) begin : g_col
      alias arr_a[1][gr][gc] = arr_b[3][1];
    end
  end

  // Partial bit-slice alias between distinct unpacked array elements.
  alias arr_a[0][1][0][3:0] = arr_b[0][0][7:4];

  // Chained 3-way alias across two unpacked arrays and a scalar net.
  alias arr_a[0][0][0] = arr_b[1][0] = scalar_w;

  // Multi-dimensional packed signal slices (const range & indexed part-select).
  wire [3:0][7:0] p_desc;
  wire [7:0] q_vec;
  alias p_desc[1][3:0]    = q_vec[3:0];
  alias p_desc[2][4 +: 4] = q_vec[7:4];

  logic       en_a = 1'b1, en_b = 1'b0;
  logic [7:0] val_a = 8'hA5, val_b = 8'h3C;
  assign arr_a[1][0][2] = en_a ? val_a : 8'hZZ;
  assign arr_b[3][1]    = en_b ? val_b : 8'hZZ;

  logic [7:0] obs_b, obs_a;
  always_comb obs_b = arr_b[3][1];
  always_comb obs_a = arr_a[1][0][2];

  logic [3:0] slice_drv = 4'hA;
  assign arr_a[0][1][0][7:4] = 4'h5;
  assign arr_b[0][0][7:4]    = slice_drv;
  assign arr_b[0][0][3:0]    = 4'h3;

  logic       en_s = 1'b1, en_c0 = 1'b0;
  assign scalar_w       = en_s  ? 8'h77 : 8'hZZ;
  assign arr_a[0][0][0] = en_c0 ? 8'h42 : 8'hZZ;

  logic [3:0] pd1_drv = 4'h9;
  logic [3:0] qhi_drv = 4'hE;
  assign p_desc[1][3:0] = pd1_drv;
  assign q_vec[7:4]     = qhi_drv;

  // Narrow signed RHS driven onto wider aliased unpacked array element (IEEE §10.7).
  wire [15:0] wide_s_arr [2];
  wire [15:0] wide_s_alias;
  alias wide_s_arr[0] = wide_s_alias;
  logic signed [7:0] narrow_neg = 8'shFF;
  assign wide_s_arr[0] = narrow_neg;

  // Narrow unsigned RHS driven onto wider aliased unpacked array element.
  wire [15:0] wide_u_arr [2];
  wire [15:0] wide_u_alias;
  alias wide_u_arr[0] = wide_u_alias;
  logic [7:0] narrow_u = 8'hFF;
  assign wide_u_arr[0] = narrow_u;

  initial begin
    #1;
    $display("S1 a=%02h b=%02h oa=%02h ob=%02h", arr_a[1][0][2], arr_b[3][1], obs_a, obs_b);
    $display("SL1 a=%02h b=%02h", arr_a[0][1][0], arr_b[0][0]);
    $display("CH1 a=%02h b=%02h s=%02h", arr_a[0][0][0], arr_b[1][0], scalar_w);
    $display("PK1 q=%02h p2=%02h", q_vec, p_desc[2]);
    $display("SX1 sa=%04h sn=%04h ua=%04h un=%04h",
             wide_s_arr[0], wide_s_alias, wide_u_arr[0], wide_u_alias);

    // Reverse direction: arr_a -> Z, arr_b -> 8'h3C.
    en_a = 1'b0; en_b = 1'b1; val_b = 8'h3C;
    // Update partial-slice driver (must not latch old feedback value).
    slice_drv = 4'hC;
    // Flip 3-way alias driver from scalar_w to arr_a[0][0][0].
    en_s = 1'b0; en_c0 = 1'b1;
    #1;
    $display("S2 a=%02h b=%02h oa=%02h ob=%02h", arr_a[1][0][2], arr_b[3][1], obs_a, obs_b);
    $display("SL2 a=%02h b=%02h", arr_a[0][1][0], arr_b[0][0]);
    $display("CH2 a=%02h b=%02h s=%02h", arr_a[0][0][0], arr_b[1][0], scalar_w);

    // Contention: arr_a -> 8'hF0, arr_b -> 8'h0F -> both 8'hXX.
    en_a = 1'b1; val_a = 8'hF0; en_b = 1'b1; val_b = 8'h0F;
    #1;
    $display("S3 a=%02h b=%02h", arr_a[1][0][2], arr_b[3][1]);

    // Release: arr_a -> 8'hZZ while arr_b holds 8'h0F -> both 8'h0F.
    en_a = 1'b0;
    #1;
    $display("S4 a=%02h b=%02h", arr_a[1][0][2], arr_b[3][1]);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  const auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const std::string& out = res->stdout_text;
  EXPECT_NE(out.find("S1 a=a5 b=a5 oa=a5 ob=a5\n"), std::string::npos) << out;
  EXPECT_NE(out.find("SL1 a=5a b=a3\n"), std::string::npos) << out;
  EXPECT_NE(out.find("CH1 a=77 b=77 s=77\n"), std::string::npos) << out;
  EXPECT_NE(out.find("PK1 q=e9 p2=ez\n"), std::string::npos) << out;
  EXPECT_NE(out.find("SX1 sa=ffff sn=ffff ua=00ff un=00ff\n"), std::string::npos) << out;
  EXPECT_NE(out.find("S2 a=3c b=3c oa=3c ob=3c\n"), std::string::npos) << out;
  EXPECT_NE(out.find("SL2 a=5c b=c3\n"), std::string::npos) << out;
  EXPECT_NE(out.find("CH2 a=42 b=42 s=42\n"), std::string::npos) << out;
  EXPECT_NE(out.find("S3 a=xx b=xx\n"), std::string::npos) << out;
  EXPECT_NE(out.find("S4 a=0f b=0f\n"), std::string::npos) << out;
}

TEST(SimKernelTest, StaticConstEvalOobSelectAndMixedSignedOps) {
  const auto design = frontend::CompileString("const_eval_oob_mixed.sv", R"(
module top;
  localparam int NEG = -1;
  localparam logic signed [7:0] S8 = 8'shFF;
  localparam logic [15:0] U16 = 16'h0000;
  localparam logic signed [15:0] S16 = 16'sh0000;
  localparam logic [63:0] BIG_U = 64'hFFFF_FFFF_FFFF_FFFF;

  // Signal initializers are lowered via Lowerer::EvalStaticLogic.
  // IEEE §11.5.1: OOB bit/part-selects must never sign-extend.
  logic [3:0] oob_slice = NEG[35:32];
  logic       oob_bit   = NEG[32];
  logic [7:0] part_oob  = NEG[35:28];
  logic [3:0] oob_lo    = NEG[-1:-4];
  logic [3:0] oob_plus  = NEG[32 +: 4];

  // IEEE §11.8.1: mixed signed/unsigned bitwise ops must zero-extend BOTH operands.
  logic [15:0] or_mix    = S8 | U16;
  logic [15:0] and_mix   = S8 & 16'hFFFF;
  logic [15:0] xor_mix   = S8 ^ U16;
  logic [15:0] xnor_mix  = S8 ~^ U16;
  logic [15:0] or_both_s = S8 | S16;

  // IEEE §11.8.1: unsigned & mixed-signedness arithmetic/div/mod/rel ops.
  logic [63:0] udiv      = BIG_U / 64'd2;
  logic [63:0] umod      = BIG_U % 64'd10;
  logic [15:0] add_mix   = S8 + 16'd1;
  logic [15:0] sub_mix   = 16'd256 - S8;
  logic [15:0] mul_mix   = S8 * 16'd2;
  int          sdiv_neg  = (-32'sd7) / 32'sd2;
  logic        u_lt      = (BIG_U < 64'd1);
  logic        s_lt      = (-32'sd1 < 32'sd1);

  initial begin
    $display("OOB s=%01h b=%01b p=%02h lo=%01h pl=%01h",
             oob_slice, oob_bit, part_oob, oob_lo, oob_plus);
    $display("BIT or=%04h and=%04h xor=%04h xnor=%04h bs=%04h",
             or_mix, and_mix, xor_mix, xnor_mix, or_both_s);
    $display("AR1 udiv=%016h umod=%0d", udiv, umod);
    $display("AR2 add=%04h sub=%04h mul=%04h sdiv=%0d ult=%01b slt=%01b",
             add_mix, sub_mix, mul_mix, sdiv_neg, u_lt, s_lt);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  const auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const std::string& out = res->stdout_text;
  EXPECT_NE(out.find("OOB s=0 b=0 p=0f lo=0 pl=0\n"), std::string::npos) << out;
  EXPECT_NE(out.find("BIT or=00ff and=00ff xor=00ff xnor=ff00 bs=ffff\n"), std::string::npos)
      << out;
  EXPECT_NE(out.find("AR1 udiv=7fffffffffffffff umod=5\n"), std::string::npos) << out;
  EXPECT_NE(out.find("AR2 add=0100 sub=0001 mul=01fe sdiv=-3 ult=0 slt=1\n"), std::string::npos)
      << out;
}

TEST(SimKernelTest, IncDecTightLoopsAndNestedCalls) {
  const auto design = frontend::CompileString("incdec_hot.sv", R"(
module incdec_hot;
  function automatic int nested_step(input int n);
    int a, b, c, d, acc;
    a = n;
    b = a++;
    c = ++a;
    d = a--;
    acc = --a;
    return b * 1000 + c * 100 + d * 10 + acc;
  endfunction

  function automatic int sum_incdec(input int limit);
    int i, s;
    s = 0;
    for (i = 0; i < limit; i++) begin
      s = s + i;
    end
    for (i = limit; i > 0; --i) begin
      s = s + i;
    end
    return s;
  endfunction

  logic [31:0] seed = 32'd3;
  wire  [31:0] cont_val = nested_step(seed);

  initial begin
    int k, p1, p2, p3, p4, loop_sum;
    #1;
    k = 10;
    p1 = k++;
    p2 = ++k;
    p3 = k--;
    p4 = --k;
    loop_sum = 0;
    for (int i = 0; i < 100; i++) begin
      loop_sum = loop_sum + i;
    end
    $display("P=%0d,%0d,%0d,%0d,%0d SUM=%0d FN=%0d CONT=%0d",
             p1, p2, p3, p4, k, loop_sum, sum_incdec(10), cont_val);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel scalar_k(*design, RunOptions{.backend = BackendKind::kCpuScalar});
  const auto sres = scalar_k.Run();
  ASSERT_TRUE(sres.has_value()) << sres.error().Format();
  EXPECT_EQ(sres->stdout_text, "P=10,12,12,10,10 SUM=4950 FN=100 CONT=3553\n");

  Kernel par_k(*design, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
  const auto pres = par_k.Run();
  ASSERT_TRUE(pres.has_value()) << pres.error().Format();
  EXPECT_EQ(pres->stdout_text, sres->stdout_text);
}

TEST(SimKernelTest, ResizeForAssignWidthSignedAndFourStateExtension) {
  // Direct unit checks on `Logic4::ResizeForAssign` (const& and && overloads).
  const Logic4 s4_neg = Logic4::FromI64(4u, -5, true);
  const Logic4 s2u = s4_neg.ResizeForAssign(16u, false);
  EXPECT_EQ(s2u.Width(), 16u);
  EXPECT_FALSE(s2u.IsSigned());
  EXPECT_EQ(s2u.ToU64(), 0xFFFBu);

  const Logic4 u4_hi = Logic4::FromU64(4u, 0xBu, false);
  const Logic4 u2s = u4_hi.ResizeForAssign(16u, true);
  EXPECT_EQ(u2s.Width(), 16u);
  EXPECT_TRUE(u2s.IsSigned());
  EXPECT_EQ(u2s.ToU64(), 0x000Bu);

  Logic4 flip_src = Logic4::FromU64(8u, 0x81u, true);
  const Logic4 flipped = std::move(flip_src).ResizeForAssign(8u, false);
  EXPECT_EQ(flipped.Width(), 8u);
  EXPECT_FALSE(flipped.IsSigned());
  EXPECT_EQ(flipped.ToU64(), 0x81u);

  const Logic4 s4_x = Logic4::FromWordPair(4u, true, 0b0010u, 0b1000u);
  const Logic4 sx_ext = s4_x.ResizeForAssign(12u, false);
  EXPECT_EQ(sx_ext.Width(), 12u);
  EXPECT_FALSE(sx_ext.IsSigned());
  for (uint32_t b = 3u; b < 12u; ++b) {
    EXPECT_EQ(sx_ext.Bit(b), Bit4::kX);
  }
  EXPECT_EQ(sx_ext.Bit(1u), Bit4::kOne);

  const Logic4 s4_z = Logic4::FromWordPair(4u, true, 0b1101u, 0b1000u);
  const Logic4 sz_ext = s4_z.ResizeForAssign(12u, false);
  for (uint32_t b = 3u; b < 12u; ++b) {
    EXPECT_EQ(sz_ext.Bit(b), Bit4::kZ);
  }
  EXPECT_EQ(sz_ext.Bit(0u), Bit4::kOne);

  const Logic4 u4_x = Logic4::FromWordPair(4u, false, 0b0010u, 0b1000u);
  const Logic4 ux_ext = u4_x.ResizeForAssign(12u, true);
  EXPECT_TRUE(ux_ext.IsSigned());
  EXPECT_EQ(ux_ext.Bit(3u), Bit4::kX);
  for (uint32_t b = 4u; b < 12u; ++b) {
    EXPECT_EQ(ux_ext.Bit(b), Bit4::kZero);
  }

  // End-to-end IEEE §10.7 / §11.8 simulation verification (scalar + parallel).
  const auto design = frontend::CompileString("resize_assign_edge.sv", R"(
module resize_assign_edge;
  logic signed [3:0]  s4_neg  = -4'sd5;
  logic        [3:0]  u4_hi   = 4'b1011;
  logic signed [3:0]  s4_x    = 4'bx010;
  logic signed [3:0]  s4_z    = 4'bz101;
  logic        [3:0]  u4_x    = 4'bx010;
  logic signed [15:0] s16_src = -16'sd85;

  logic        [15:0] dst_s2u;
  logic signed [15:0] dst_u2s;
  logic signed [7:0]  dst_trunc;
  logic        [7:0]  dst_sx;
  logic        [7:0]  dst_sz;
  logic signed [7:0]  dst_ux;

  function automatic logic [15:0] widen_s2u(input logic signed [3:0] v);
    logic [15:0] loc;
    loc = v;
    return loc;
  endfunction

  always_comb begin
    dst_s2u   = s4_neg;
    dst_u2s   = u4_hi;
    dst_trunc = s16_src;
    dst_sx    = s4_x;
    dst_sz    = s4_z;
    dst_ux    = u4_x;
  end

  initial begin
    #1;
    $display("S2U=%04h U2S=%04h TR=%02h FN=%04h SX=%08b SZ=%08b UX=%08b",
             dst_s2u, dst_u2s, dst_trunc, widen_s2u(s4_neg), dst_sx, dst_sz, dst_ux);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel scalar_k(*design, RunOptions{.backend = BackendKind::kCpuScalar});
  const auto sres = scalar_k.Run();
  ASSERT_TRUE(sres.has_value()) << sres.error().Format();
  EXPECT_EQ(sres->stdout_text,
            "S2U=fffb U2S=000b TR=ab FN=fffb SX=xxxxx010 SZ=zzzzz101 UX=0000x010\n");

  Kernel par_k(*design, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
  const auto pres = par_k.Run();
  ASSERT_TRUE(pres.has_value()) << pres.error().Format();
  EXPECT_EQ(pres->stdout_text, sres->stdout_text);
}

TEST(SimKernelTest, MarshaledMethodCallsMixedDirsTypesAndDefaults) {
  const auto design = frontend::CompileString("marshal_method_test.sv", R"(
module marshal_method_test;
  typedef struct packed {
    logic [7:0] tag;
    logic [7:0] val;
  } pkt_t;

  class worker;
    int bias;
    function new(int b = 5);
      bias = b;
    endfunction

    function int compute(input int a, output int out_sum, inout int io_v,
                         ref int r_cnt, input string label, input real scale,
                         input pkt_t p, input int q_in[$], input int def_k = bias);
      int q_sum;
      q_sum = 0;
      for (int i = 0; i < q_in.size(); i++) q_sum = q_sum + q_in[i];
      q_in.push_back(999);
      out_sum = a + io_v + def_k + int'(p.tag) + int'(p.val);
      io_v = io_v * 2;
      r_cnt = r_cnt + 1;
      if (label == "ok") return out_sum + q_sum + int'(scale * 2.0);
      return -1;
    endfunction

    function void bump_void(input int a, const ref int c_bias, inout int io_v,
                            ref int q_ref[$], input string tag);
      io_v = io_v + a + c_bias;
      if (tag == "go") q_ref.push_back(a);
    endfunction

    function int sum10(int a0, int a1, int a2, int a3, int a4,
                       int a5, int a6, int a7, int a8, int a9);
      return a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8 + a9;
    endfunction
  endclass

  function automatic int invoke_void_method(worker w_in, const ref int c_b,
                                            inout int io_v, ref int q_ref[$]);
    w_in.bump_void(5, c_b, io_v, q_ref, "go");
    return io_v;
  endfunction

  initial begin
    worker w;
    int out_s, io_v, ref_c, c_b, res, io_ret, s10;
    int q[$];
    pkt_t p;
    w = new(7);
    q.push_back(10);
    q.push_back(20);
    p.tag = 8'd3;
    p.val = 8'd4;
    io_v = 6;
    ref_c = 100;
    c_b = 2;
    out_s = 0;
    res = w.compute(2, out_s, io_v, ref_c, "ok", 2.5, p, q);
    io_ret = invoke_void_method(w, c_b, io_v, q);
    s10 = w.sum10(1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
    $display("RES=%0d OUT=%0d IO=%0d IORET=%0d REF=%0d QSZ=%0d QLAST=%0d S10=%0d",
             res, out_s, io_v, io_ret, ref_c, q.size(), q[q.size() - 1], s10);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  const auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "RES=57 OUT=22 IO=19 IORET=19 REF=101 QSZ=3 QLAST=5 S10=55\n");
}

TEST(SimKernelTest, FastSyncForLoopsAndSuspendingForFallback) {
  const auto design = frontend::CompileString("fast_for_loop_test.sv", R"(
module fast_for_loop_test;
  logic [255:0] wide_acc = 256'd0;
  logic [31:0]  nba_last = 32'd0;
  int           task_out = 0;

  task automatic find_first_product(input int limit, output int out_v);
    out_v = -1;
    for (int i = 1; i <= limit; i++) begin
      for (int j = 1; j <= limit; j++) begin
        if ((i * j) == 24 && i > 3) begin
          out_v = i * 100 + j;
          return;
        end
      end
    end
  endtask

  initial begin
    int s_bc, nested_s, delayed_s;
    s_bc = 0;
    for (int i = 0; i < 20; i++) begin
      if ((i % 2) == 0) continue;
      if (i > 11) break;
      s_bc = s_bc + i;
    end

    nested_s = 0;
    for (int r = 0; r < 5; r++) begin
      for (int c = 0; c < 4; c++) begin
        if (c == 2) continue;
        if (r == 4 && c == 1) break;
        nested_s = nested_s + (r * 10 + c);
      end
    end

    for (int w = 1; w <= 10; w++) begin
      wide_acc = (wide_acc << 16) | {240'd0, w[15:0]};
      nba_last <= w * 10;
    end

    find_first_product(10, task_out);

    delayed_s = 0;
    for (int d = 1; d <= 4; d++) begin
      #1;
      delayed_s = delayed_s + d;
    end

    $display("BC=%0d NEST=%0d TASK=%0d WHI=%08h WLO=%016h NBA=%0d DEL=%0d T=%0t",
             s_bc, nested_s, task_out, wide_acc[159:128], wide_acc[63:0], nba_last, delayed_s,
             $time);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel scalar_k(*design, RunOptions{.backend = BackendKind::kCpuScalar});
  const auto sres = scalar_k.Run();
  ASSERT_TRUE(sres.has_value()) << sres.error().Format();
  EXPECT_EQ(sres->stdout_text,
            "BC=36 NEST=236 TASK=406 WHI=00010002 WLO=000700080009000a NBA=100 DEL=10 T=4\n");
  EXPECT_EQ(sres->end_time, 4u);

  Kernel par_k(*design, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
  const auto pres = par_k.Run();
  ASSERT_TRUE(pres.has_value()) << pres.error().Format();
  EXPECT_EQ(pres->stdout_text, sres->stdout_text);
  EXPECT_EQ(pres->end_time, sres->end_time);
}

TEST(SimKernelTest, Wide1024PlanarSlicesStaticDynamicNestedOobForced) {
  const auto design = frontend::CompileString("wide_1024_planar_slices.sv", R"(
module wide_1024_planar_slices;
  logic [1023:0]      desc_bus;
  logic [0:1023]      asc_bus;
  logic [7:0][127:0]  pmat;
  bit   [7:0][127:0]  pmat2s;
  int                 idx;
  int                 asc_i;
  int                 oob_i;
  int                 neg_i;

  logic [63:0]  comb_s64;
  logic [31:0]  comb_dyn32;
  logic [127:0] comb_wide128;
  logic [63:0]  comb_nested;
  logic [15:0]  comb_nested_oob4s;
  logic [15:0]  comb_nested_oob2s;
  logic [31:0]  comb_asc32;
  logic [7:0]   comb_oob_hi;
  logic [7:0]   comb_oob_lo;
  logic [63:0]  comb_span_force;

  always_comb begin
    comb_s64          = desc_bus[511:448];
    comb_dyn32        = desc_bus[(idx * 32) +: 32];
    comb_wide128      = desc_bus[639:512];
    comb_nested       = pmat[4][79:16];
    comb_nested_oob4s = pmat[4][oob_i +: 16];
    comb_nested_oob2s = pmat2s[4][oob_i +: 16];
    comb_asc32        = asc_bus[asc_i +: 32];
    comb_oob_hi       = desc_bus[1020 +: 8];
    comb_oob_lo       = desc_bus[neg_i +: 8];
    comb_span_force   = desc_bus[559:496];
  end

  initial begin
    logic [7:0][127:0] loc_mat;
    logic [63:0]       loc_nested;
    logic [15:0]       loc_oob;

    desc_bus           = 1024'd0;
    desc_bus[31:0]     = 32'h1111_2222;
    desc_bus[511:448]  = 64'h0123_4567_89ab_cdef;
    desc_bus[543:512]  = 32'ha5a5_5a5a;
    desc_bus[575:544]  = 32'hdead_beef;
    desc_bus[607:576]  = 32'h1357_2468;
    desc_bus[639:608]  = 32'hfedc_ba98;
    desc_bus[1023:992] = 32'h8888_9999;

    asc_bus           = 1024'd0;
    asc_bus[0:31]     = 32'habcd_ef01;
    asc_bus[512:543]  = 32'h5566_7788;
    asc_bus[992:1023] = 32'hface_feed;

    pmat    = desc_bus;
    pmat[5] = {96'd0, 32'h1122_3344};
    pmat2s  = pmat;

    idx   = 17;
    asc_i = 512;
    oob_i = 120;
    neg_i = -4;
    #1;

    loc_mat    = pmat;
    loc_nested = loc_mat[4][79:16];
    loc_oob    = loc_mat[4][oob_i +: 16];

    $display("PRE S64=%016h DYN=%08h W128=%032h NEST=%016h NOOB4=%04h NOOB2=%04h ASC=%08h HI=%02h LO=%02h LN=%016h LOOB=%04h",
             comb_s64, comb_dyn32, comb_wide128, comb_nested, comb_nested_oob4s,
             comb_nested_oob2s, comb_asc32, comb_oob_hi, comb_oob_lo, loc_nested, loc_oob);

    force desc_bus[543:512] = 32'hcafe_babe;
    #1;
    $display("FRC SL32=%08h W128LO=%08h SPAN=%016h",
             desc_bus[543:512], comb_wide128[31:0], comb_span_force);

    release desc_bus[543:512];
    #1;
    $display("REL SL32=%08h W128LO=%08h", desc_bus[543:512], comb_wide128[31:0]);
    desc_bus[543:512] = 32'h7654_3210;
    #1;
    $display("POST SL32=%08h W128LO=%08h", desc_bus[543:512], comb_wide128[31:0]);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const std::string expected =
      "PRE S64=0123456789abcdef DYN=deadbeef W128=fedcba9813572468deadbeefa5a55a5a "
      "NEST=2468deadbeefa5a5 NOOB4=xxfe NOOB2=00fe ASC=55667788 HI=x8 LO=2x "
      "LN=2468deadbeefa5a5 LOOB=xxfe\n"
      "FRC SL32=cafebabe W128LO=cafebabe SPAN=beefcafebabe0123\n"
      "REL SL32=cafebabe W128LO=cafebabe\n"
      "POST SL32=76543210 W128LO=76543210\n";

  Kernel scalar_k(*design, RunOptions{.backend = BackendKind::kCpuScalar});
  const auto sres = scalar_k.Run();
  ASSERT_TRUE(sres.has_value()) << sres.error().Format();
  EXPECT_EQ(sres->stdout_text, expected);

  Kernel par_k(*design, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
  const auto pres = par_k.Run();
  ASSERT_TRUE(pres.has_value()) << pres.error().Format();
  EXPECT_EQ(pres->stdout_text, sres->stdout_text);
}

TEST(SimKernelTest, WideConcatReplicateFourStateAndDynamicCount) {
  const auto design = frontend::CompileString("wide_concat_replicate_4s.sv", R"(
module wide_concat_replicate_4s;
  logic [63:0]  p0;
  logic [64:0]  p1;
  logic [62:0]  p2;
  logic [63:0]  p3;
  logic [32:0]  u33;
  logic [255:0] comb_cat256;
  logic [511:0] comb_rep512;
  logic [263:0] comb_rep_unaligned;
  logic [127:0] comb_zcat;

  always_comb begin
    comb_cat256        = {p3, p2, p1, p0};
    comb_rep512        = {4{{p3, p0}}};
    comb_rep_unaligned = {8{u33}};
    comb_zcat          = {{0{32'hdead_beef}}, p3, p0};
  end

  initial begin
    int           dyn_n;
    int           dyn_zero;
    string        dyn_s;
    string        dyn_s0;
    logic [255:0] proc_cat256;
    logic [255:0] dyn_v;
    bit           ok_cat;
    bit           ok_rep;
    bit           ok_unaligned;
    bit           ok_zcat;
    bit           ok_dynv;

    p0  = 64'h1234_5678_9abc_def0;
    p1  = {1'bx, 64'hfedc_ba98_7654_3210};
    p2  = {3'bz10, 60'h1234_5678_9abc_def};
    p3  = 64'h00ff_zzxx_aa55_1122;
    u33 = 33'b1_1010_0101_xxxx_zzzz_1100_0011_1001_0110;
    #1;

    proc_cat256 = {p3, p2, p1, p0};
    ok_cat = (comb_cat256 === proc_cat256) &&
             (comb_cat256[63:0] === p0) &&
             (comb_cat256[128:64] === p1) &&
             (comb_cat256[191:129] === p2) &&
             (comb_cat256[255:192] === p3);

    ok_rep = (comb_rep512[127:0] === {p3, p0}) &&
             (comb_rep512[255:128] === {p3, p0}) &&
             (comb_rep512[383:256] === {p3, p0}) &&
             (comb_rep512[511:384] === {p3, p0});

    ok_unaligned = 1'b1;
    for (int k = 0; k < 8; k++) begin
      if (comb_rep_unaligned[k * 33 +: 33] !== u33) begin
        ok_unaligned = 1'b0;
      end
    end

    ok_zcat = (comb_zcat === {p3, p0});

    dyn_n    = 3;
    dyn_zero = 0;
    dyn_s    = {dyn_n{"XY"}};
    dyn_s0   = {dyn_zero{"XY"}};
    dyn_v    = {dyn_n{p0}};
    ok_dynv  = (dyn_v === {64'd0, p0, p0, p0});

    $display("CAT=%0d REP=%0d UNA=%0d ZCAT=%0d DYNV=%0d DYNS=%s DYN0=%0d",
             ok_cat, ok_rep, ok_unaligned, ok_zcat, ok_dynv, dyn_s, dyn_s0.len());
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const std::string expected = "CAT=1 REP=1 UNA=1 ZCAT=1 DYNV=1 DYNS=XYXYXY DYN0=0\n";

  Kernel scalar_k(*design, RunOptions{.backend = BackendKind::kCpuScalar});
  const auto sres = scalar_k.Run();
  ASSERT_TRUE(sres.has_value()) << sres.error().Format();
  EXPECT_EQ(sres->stdout_text, expected);

  Kernel par_k(*design, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
  const auto pres = par_k.Run();
  ASSERT_TRUE(pres.has_value()) << pres.error().Format();
  EXPECT_EQ(pres->stdout_text, sres->stdout_text);
}

TEST(SimKernelTest, Wide256FourStateCompareReduceAndTernaryTMerge) {
  const auto design = frontend::CompileString("wide_256_cmp_red_tmerge.sv", R"(
module wide_256_cmp_red_tmerge;
  logic [255:0] a;
  logic [255:0] b;
  logic [255:0] cx;
  logic [255:0] cz;
  logic [255:0] all1;
  logic [255:0] one_hi;
  logic [255:0] all1_x;
  logic [255:0] zero_z;
  logic [255:0] ta;
  logic [255:0] tb;
  logic         cond_x;

  logic         c_eq_ab, c_eq_ax, c_ceq_ax, c_ceq_xx, c_weq_az, c_weq_xa;
  logic [1:0]   c_casez_hit, c_casex_hit;
  logic         r_and1, r_nand1, r_or1, r_nor1, r_xor1, r_xnor1;
  logic         r_and_x, r_or_x, r_xor_x, r_and_z, r_or_z;
  logic         oh_hi, oh0_hi, oh_z, oh0_z;
  int           cnt_all1, cnt_x, cnt_z;
  logic [255:0] comb_tmerge;

  always_comb begin
    c_eq_ab  = (a == b);
    c_eq_ax  = (a == cx);
    c_ceq_ax = (a === cx);
    c_ceq_xx = (cx === cx);
    c_weq_az = (a ==? cz);
    c_weq_xa = (cx ==? a);

    casez (a)
      {64'h0000_0000_0000_000?, 192'h0}: c_casez_hit = 2'd1;
      default:                           c_casez_hit = 2'd0;
    endcase

    casex (cx)
      {64'h0000_0000_0000_0001, 192'h0}: c_casex_hit = 2'd2;
      default:                           c_casex_hit = 2'd0;
    endcase

    r_and1  = &all1;
    r_nand1 = ~&all1;
    r_or1   = |all1;
    r_nor1  = ~|all1;
    r_xor1  = ^all1;
    r_xnor1 = ~^all1;
    r_and_x = &all1_x;
    r_or_x  = |all1_x;
    r_xor_x = ^all1_x;
    r_and_z = &zero_z;
    r_or_z  = |zero_z;

    oh_hi    = $onehot(one_hi);
    oh0_hi   = $onehot0(one_hi);
    oh_z     = $onehot(zero_z);
    oh0_z    = $onehot0(zero_z);
    cnt_all1 = $countones(all1);
    cnt_x    = $countones(all1_x);
    cnt_z    = $countones(zero_z);

    comb_tmerge = cond_x ? ta : tb;
  end

  initial begin
    logic [255:0] proc_tmerge;
    logic [255:0] exp_tmerge;

    a      = {64'h0000_0000_0000_0001, 192'h0};
    b      = {64'h0000_0000_0000_0001, 192'h0};
    cx     = {64'h0000_0000_0000_000x, 192'h0};
    cz     = {64'h0000_0000_0000_000z, 192'h0};
    all1   = {256{1'b1}};
    one_hi = {1'b1, 255'b0};
    all1_x = {1'bx, {255{1'b1}}};
    zero_z = {1'bz, 255'b0};
    cond_x = 1'bx;

    ta = {32'hf0f0_0f0f, 128'h0, 32'hzzzz_0000, 32'haaaa_5555, 32'h0000_ffff};
    tb = {32'hf000_000f, 128'h0, 32'hzzzz_0000, 32'h5555_aaaa, 32'h0000_ffff};
    exp_tmerge = {32'hf0x0_0x0f, 128'h0, 32'hxxxx_0000, 32'hxxxx_xxxx, 32'h0000_ffff};
    #1;

    proc_tmerge = cond_x ? ta : tb;

    $display("CMP=%b%b%b%b%b%b CASE=%0d%0d RED=%b%b%b%b%b%b%b%b%b%b%b OH=%b%b%b%b CNT=%0d,%0d,%0d TM=%0d%0d",
             c_eq_ab, c_eq_ax, c_ceq_ax, c_ceq_xx, c_weq_az, c_weq_xa,
             c_casez_hit, c_casex_hit,
             r_and1, r_nand1, r_or1, r_nor1, r_xor1, r_xnor1,
             r_and_x, r_or_x, r_xor_x, r_and_z, r_or_z,
             oh_hi, oh0_hi, oh_z, oh0_z,
             cnt_all1, cnt_x, cnt_z,
             (comb_tmerge === exp_tmerge), (proc_tmerge === exp_tmerge));
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const std::string expected =
      "CMP=1x011x CASE=12 RED=101001x1x0x OH=1101 CNT=256,255,0 TM=11\n";

  Kernel scalar_k(*design, RunOptions{.backend = BackendKind::kCpuScalar});
  const auto sres = scalar_k.Run();
  ASSERT_TRUE(sres.has_value()) << sres.error().Format();
  EXPECT_EQ(sres->stdout_text, expected);

  Kernel par_k(*design, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
  const auto pres = par_k.Run();
  ASSERT_TRUE(pres.has_value()) << pres.error().Format();
  EXPECT_EQ(pres->stdout_text, sres->stdout_text);
}

TEST(SimKernelTest, ContextDeterminedSignedUnsignedExtensionEdgeCases) {
  const auto design = frontend::CompileString("context_signed_unsigned_ext.sv", R"(
module context_signed_unsigned_ext;
  logic signed [3:0] sn4;
  logic        [7:0] u8;
  logic        [7:0] u8_ff;
  logic signed [7:0] s8;
  logic              cond1;

  logic [7:0] c_add_u;
  logic       c_eq_u;
  logic [7:0] c_assign_s;
  logic [7:0] c_add_s;
  logic [7:0] c_tern_u;
  logic [7:0] c_tern_s;
  logic       c_scast_lt;
  logic [7:0] c_ucast;
  logic [7:0] c_shift_u;

  always_comb begin
    c_add_u    = u8 + sn4;
    c_eq_u     = (u8_ff == sn4);
    c_assign_s = sn4;
    c_add_s    = sn4 + s8;
    c_tern_u   = cond1 ? sn4 : u8;
    c_tern_s   = cond1 ? sn4 : s8;
    c_scast_lt = ($signed(u8_ff) < 8'sd0);
    c_ucast    = $unsigned(sn4);
    c_shift_u  = (sn4 + 4'd0) << 1;
  end

  initial begin
    logic [7:0] p_add_u, p_assign_s, p_add_s, p_tern_u, p_tern_s, p_ucast, p_shift_u;
    logic       p_eq_u, p_scast_lt;

    sn4   = -4'sd1;
    u8    = 8'd1;
    u8_ff = 8'hff;
    s8    = 8'sd1;
    cond1 = 1'b1;
    #1;

    p_add_u    = u8 + sn4;
    p_eq_u     = (u8_ff == sn4);
    p_assign_s = sn4;
    p_add_s    = sn4 + s8;
    p_tern_u   = cond1 ? sn4 : u8;
    p_tern_s   = cond1 ? sn4 : s8;
    p_scast_lt = ($signed(u8_ff) < 8'sd0);
    p_ucast    = $unsigned(sn4);
    p_shift_u  = (sn4 + 4'd0) << 1;

    $display("COMB %02h %0d %02h %02h %02h %02h %0d %02h %02h",
             c_add_u, c_eq_u, c_assign_s, c_add_s, c_tern_u, c_tern_s,
             c_scast_lt, c_ucast, c_shift_u);
    $display("PROC %02h %0d %02h %02h %02h %02h %0d %02h %02h",
             p_add_u, p_eq_u, p_assign_s, p_add_s, p_tern_u, p_tern_s,
             p_scast_lt, p_ucast, p_shift_u);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const std::string expected =
      "COMB 10 0 ff 00 0f ff 1 0f 1e\n"
      "PROC 10 0 ff 00 0f ff 1 0f 1e\n";

  Kernel scalar_k(*design, RunOptions{.backend = BackendKind::kCpuScalar});
  const auto sres = scalar_k.Run();
  ASSERT_TRUE(sres.has_value()) << sres.error().Format();
  EXPECT_EQ(sres->stdout_text, expected);

  Kernel par_k(*design, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
  const auto pres = par_k.Run();
  ASSERT_TRUE(pres.has_value()) << pres.error().Format();
  EXPECT_EQ(pres->stdout_text, sres->stdout_text);
}

}  // namespace
}  // namespace svpp::sim
