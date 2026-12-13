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

}  // namespace
}  // namespace svpp::sim
