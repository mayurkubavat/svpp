// =============================================================================
// svpp_scale_test_helpers.hpp — Shared Helpers for Scale Compile/Ckpt/GC Suites
// =============================================================================

#pragma once

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::test_scale {

struct ScopedTempDir {
  std::filesystem::path dir;
  explicit ScopedTempDir(const std::string& tag) {
    dir = std::filesystem::temp_directory_path() / ("svpp_scale_" + tag);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

inline void WriteText(const std::filesystem::path& p, const std::string& content) {
  std::filesystem::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open()) << p.string();
  out << content;
  ASSERT_TRUE(out.good());
}

inline void ExpectStateBuffersBitIdentical(const ir::SimDesign& design, const StateBuffer& a,
                                           const StateBuffer& b) {
  ASSERT_EQ(a.SignalCount(), b.SignalCount());
  for (size_t i = 0; i < a.SignalCount(); ++i) {
    const SignalId sid(static_cast<uint32_t>(i));
    EXPECT_EQ(a.ReadEffective(sid).value(), b.ReadEffective(sid).value())
        << "effective mismatch on " << design.signals[i].full_path;
    EXPECT_EQ(a.ReadDriven(sid).value(), b.ReadDriven(sid).value())
        << "driven mismatch on " << design.signals[i].full_path;
    EXPECT_EQ(a.IsForced(sid), b.IsForced(sid))
        << "force mismatch on " << design.signals[i].full_path;
  }
  ASSERT_EQ(a.ArrayCount(), b.ArrayCount());
  for (size_t ai = 0; ai < a.ArrayCount(); ++ai) {
    const ArrayId aid(static_cast<uint32_t>(ai));
    for (uint32_t e = 0; e < design.arrays[ai].total_elems; ++e) {
      EXPECT_EQ(a.ReadArrayElem(aid, e).value(), b.ReadArrayElem(aid, e).value())
          << "array mismatch on " << design.arrays[ai].full_path << "[" << e << "]";
    }
  }
}

inline std::string MultiPartRtlSource() {
  return R"(
interface bus_if #(parameter int W = 8);
  logic [W-1:0] data;
  logic         valid;
endinterface

module alu_lane #(parameter int W = 8, parameter int SEED = 3) (
  input  logic         clk,
  input  logic         rst_n,
  input  logic [W-1:0] din,
  output logic [W-1:0] dout
);
  logic [W-1:0] comb_v;
  always_comb begin
    comb_v = (din ^ W'(SEED)) + W'(1);
  end
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) dout <= '0;
    else        dout <= dout + comb_v;
  end
endmodule

module mem_bank #(parameter int W = 8) (
  input  logic         clk,
  input  logic         we,
  input  logic [3:0]   addr,
  input  logic [W-1:0] wdata,
  output logic [W-1:0] rdata
);
  logic [W-1:0] mem [0:15];
  always_ff @(posedge clk) begin
    if (we) mem[addr] <= wdata;
    rdata <= mem[addr];
  end
endmodule
)";
}

inline std::string MultiPartTbSource(int stop_cycles = 8, int din_bias = 5) {
  return "module top;\n"
         "  logic clk = 0;\n"
         "  logic rst_n = 0;\n"
         "  logic [7:0] din = 8'd" +
         std::to_string(din_bias) +
         ";\n"
         "  logic [7:0] y0, y1, rdata;\n"
         "  logic [3:0] addr = 0;\n"
         "  logic we = 1;\n"
         "  bus_if #(8) u_bus();\n"
         "  alu_lane #(8, 3) u_lane0(.clk(clk), .rst_n(rst_n), .din(din), .dout(y0));\n"
         "  alu_lane #(8, 7) u_lane1(.clk(clk), .rst_n(rst_n), .din(din), .dout(y1));\n"
         "  mem_bank #(8)    u_mem(.clk(clk), .we(we), .addr(addr), .wdata(y0 ^ y1), "
         ".rdata(rdata));\n"
         "  always #5 clk = ~clk;\n"
         "  always @(posedge clk) begin\n"
         "    if (rst_n) begin\n"
         "      din <= din + 8'd3;\n"
         "      addr <= addr + 4'd1;\n"
         "      u_bus.data <= y0 ^ y1;\n"
         "      u_bus.valid <= 1'b1;\n"
         "    end\n"
         "  end\n"
         "  initial begin\n"
         "    #12 rst_n = 1;\n"
         "    repeat (" +
         std::to_string(stop_cycles) +
         ") @(posedge clk);\n"
         "    #1;\n"
         "    $display(\"RTL y0=%0h y1=%0h rd=%0h bus=%0h\", y0, y1, rdata, u_bus.data);\n"
         "    $finish;\n"
         "  end\n"
         "endmodule\n";
}

inline std::string VipPkgSource() {
  return R"(
package vip_pkg;
  class Txn;
    int id;
    int payload;
    string tag;
    function new(int i = 0, int p = 0, string t = "tx");
      id = i;
      payload = p;
      tag = t;
    endfunction
    function int checksum();
      return (id * 31) ^ (payload + 17);
    endfunction
  endclass

  class Scoreboard;
    int total_chk;
    int count;
    int hist[string];
    Txn q[$];
    function new();
      total_chk = 0;
      count = 0;
    endfunction
    function void record(Txn t);
      q.push_back(t);
      total_chk = total_chk + t.checksum();
      hist[t.tag] = hist.exists(t.tag) ? (hist[t.tag] + 1) : 1;
      count = count + 1;
    endfunction
  endclass
endpackage
)";
}

}  // namespace svpp::test_scale
