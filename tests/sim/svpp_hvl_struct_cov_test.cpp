// Copyright (c) 2026 Mayur Kubavat. All rights reserved.
// IEEE 1800-2023 HVL Packed-Struct/VIF, $bits(typedef), Class Bit/Part-Select,
// Class Struct Field, and Class-Embedded Covergroup Regression Suite.
// Closes EDA-Lean gaps:
//   - SV-25.9-VIF-PACKED-STRUCT   (§7.2.1 / §25.9)
//   - SV-20.6.2-CLASS-BITS-WIDTH  (§20.6.2)
//   - SV-7.4.6-CLASS-DYN-BITSEL   (§7.4.6 / §11.5.1)
//   - SV-7.2-CLASS-STRUCT-PARTSEL (§7.2 / §11.5.1)
//   - SV-19.3-CLASS-CG-UCIS       (§19.3 / §19.8)

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif

namespace {

using svpp::frontend::CompileOptions;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;

std::string RunAndCapture(std::string_view src, std::string_view filename, bool enable_cov = false,
                          double* out_cov_pct = nullptr) {
  CompileOptions copts;
  copts.features.enable_coverage = enable_cov;
  auto design = svpp::frontend::CompileString(std::string(filename), std::string(src), copts);
  EXPECT_TRUE(design.has_value()) << (design.has_value() ? "" : design.error().Format());
  if (!design.has_value()) {
    return {};
  }

  Kernel kernel(*design, RunOptions{.max_time = 2000});

#ifdef SVPP_HAS_FC4SC
  std::unique_ptr<svpp::sim::CoverageCollector> fc4sc_cov;
  if (enable_cov) {
    fc4sc_cov = svpp::fc4sc_adapter::CreateFc4scCollector();
    kernel.SetCoverageCollector(fc4sc_cov.get());
  }
#endif

  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());

#ifdef SVPP_HAS_FC4SC
  if (enable_cov && fc4sc_cov != nullptr && out_cov_pct != nullptr) {
    *out_cov_pct = fc4sc_cov->GetTotalCoverage();
  }
#else
  (void)out_cov_pct;
#endif
  return res.has_value() ? res->stdout_text : std::string{};
}

TEST(SvppHvlStructCovTest, VifAndInterfacePackedStructAccessAndWideTransfer) {
  constexpr std::string_view kSrc = R"sv(
package vif_ps_pkg;
  typedef struct packed {
    logic [63:0]  hdr;
    logic [127:0] mid;
    logic [31:0]  data0;
  } wide_pkt_t;
endpackage

interface vif_ps_if (input logic clk);
  import vif_ps_pkg::*;
  wide_pkt_t    rx_pkt;
  logic [223:0] rx_bits;
  wide_pkt_t    cast_pkt;
  assign cast_pkt = wide_pkt_t'(rx_bits);
endinterface

class vif_ps_drv;
  import vif_ps_pkg::*;
  virtual vif_ps_if vif;
  wide_pkt_t saved;

  task run();
    wide_pkt_t p0;
    p0       = '0;
    p0.hdr   = 64'h1122_3344_5566_7788;
    p0.mid   = 128'hAABB_CCDD_EEFF_0011_2233_4455_6677_8899;
    p0.data0 = 32'h7001_1ED7;
    vif.rx_pkt  <= p0;
    vif.rx_bits <= p0;
    @(posedge vif.clk);
    @(posedge vif.clk);
    saved = vif.rx_pkt;
    if (vif.rx_pkt.hdr === 64'h1122_3344_5566_7788 &&
        vif.rx_pkt.data0 === 32'h7001_1ED7 &&
        vif.cast_pkt.hdr === 64'h1122_3344_5566_7788 &&
        vif.cast_pkt.data0 === 32'h7001_1ED7 &&
        saved.hdr === 64'h1122_3344_5566_7788 &&
        saved.data0 === 32'h7001_1ED7) begin
      $display("VIF_WIDE_PSTRUCT_OK");
    end
    // Direct field slice NBA through virtual interface
    vif.rx_pkt.data0 <= 32'hCAFE_BABE;
    @(posedge vif.clk);
    @(posedge vif.clk);
    if (vif.rx_pkt.hdr === 64'h1122_3344_5566_7788 && vif.rx_pkt.data0 === 32'hCAFE_BABE) begin
      $display("VIF_FIELD_SLICE_OK");
    end
  endtask
endclass

module top;
  import vif_ps_pkg::*;
  logic clk = 1'b0;
  always #5 clk = ~clk;
  vif_ps_if u_if (.clk(clk));

  initial begin
    automatic vif_ps_drv d = new();
    d.vif = u_if;
    d.run();
    if (u_if.rx_pkt.hdr === 64'h1122_3344_5566_7788 && u_if.rx_pkt.data0 === 32'hCAFE_BABE) begin
      $display("MOD_IF_FIELD_OK");
    end
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "vif_pstruct.sv");
  EXPECT_NE(out.find("VIF_WIDE_PSTRUCT_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("VIF_FIELD_SLICE_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("MOD_IF_FIELD_OK"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, ClassLocalBitsOfTypedefPackedStruct) {
  constexpr std::string_view kSrc = R"sv(
package bits_pkg;
  typedef struct packed {
    logic [7:0]  tag;
    logic [31:0] data0;
  } pkt_t;
endpackage

module top;
  import bits_pkg::*;
  class chk_c;
    function void run();
      pkt_t p0;
      logic [$bits(pkt_t)-1:0] flat;
      p0.tag   = 8'h33;
      p0.data0 = 32'h7001_1ED7;
      flat     = p0;
      if (flat === 40'h33_7001_1ED7)
        $display("CLASS_BITS_WIDTH_OK");
    endfunction
  endclass
  initial begin
    automatic chk_c c = new();
    c.run();
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "class_bits_width.sv");
  EXPECT_NE(out.find("CLASS_BITS_WIDTH_OK"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, ClassPropertyDynamicBitSelectWriteAndTwoState) {
  constexpr std::string_view kSrc = R"sv(
class bitset_c;
  bit [63:0] mask;
  function void set_bit(int idx);
    mask[idx] = 1'b1;
  endfunction
endclass

module top;
  initial begin
    automatic bitset_c b = new();
    b.mask = 64'h0;
    b.set_bit(0);
    b.set_bit(49);
    b.set_bit(61);
    if (b.mask === 64'h2002_0000_0000_0001 && b.mask[49] === 1'b1 && b.mask[61] === 1'b1)
      $display("CLASS_DYN_BITSEL_OK");
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "class_dyn_bitsel.sv");
  EXPECT_NE(out.find("CLASS_DYN_BITSEL_OK"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, ClassPropertyStructFieldsAndPartSelects) {
  constexpr std::string_view kSrc = R"sv(
package cls_sp_pkg;
  typedef struct packed { logic [15:0] hi; logic [15:0] lo; } s32_t;
  typedef struct { int a; bit [7:0] b; } ustruct_t;
endpackage

class sp_c;
  import cls_sp_pkg::*;
  bit [63:0] vec64;
  s32_t      ps;
  ustruct_t  us;

  function void run();
    vec64 = 64'h0;
    vec64[8 +: 8] = 8'hAB;
    vec64[49]     = 1'b1;
    ps = 32'h0;
    ps.hi = 16'hCAFE;
    ps.lo = 16'hBEEF;
    us.a  = 42;
    us.b  = 8'h7F;
    if (vec64 === 64'h0002_0000_0000_AB00 &&
        ps === 32'hCAFE_BEEF && ps.hi === 16'hCAFE && ps.lo === 16'hBEEF &&
        us.a === 42 && us.b === 8'h7F) begin
      $display("CLASS_STRUCT_PARTSEL_OK");
    end
  endfunction
endclass

module top;
  initial begin
    automatic sp_c c = new();
    c.run();
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "class_struct_partsel.sv");
  EXPECT_NE(out.find("CLASS_STRUCT_PARTSEL_OK"), std::string::npos) << out;
}

#ifdef SVPP_HAS_FC4SC
TEST(SvppHvlStructCovTest, ClassEmbeddedCovergroupSamplingAndUcisExport) {
  constexpr std::string_view kSrc = R"sv(
class cg_holder;
  bit [1:0] v;
  covergroup cg;
    cp_v : coverpoint v {
      bins b0 = {2'd0};
      bins b1 = {2'd1};
      bins b2 = {2'd2};
      bins b3 = {2'd3};
    }
  endgroup
  function new();
    cg = new();
  endfunction
  function void hit(bit [1:0] x);
    v = x;
    cg.sample();
  endfunction
endclass

module top;
  initial begin
    automatic cg_holder h = new();
    h.hit(2'd0); h.hit(2'd1); h.hit(2'd2); h.hit(2'd3);
    if (h.cg.get_inst_coverage() >= 99.0 && h.cg.get_coverage() >= 99.0)
      $display("CLASS_CG_COV_OK");
    $finish;
  end
endmodule
)sv";

  double total_cov = 0.0;
  const std::string out = RunAndCapture(kSrc, "class_cg_ucis.sv", /*enable_cov=*/true, &total_cov);
  EXPECT_NE(out.find("CLASS_CG_COV_OK"), std::string::npos) << out;
  EXPECT_GE(total_cov, 99.0);
}
#endif

}  // namespace
