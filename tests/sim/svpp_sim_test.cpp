#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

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

}  // namespace
}  // namespace svpp::sim
