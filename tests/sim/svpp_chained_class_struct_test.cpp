// Copyright (c) 2026 Mayur Kubavat. All rights reserved.
// IEEE 1800-2023 §7.2 / §8.2: Chained class-handle -> struct-member access
// (`a.b.s.field`, `a.b.c.s.sub.x`, `a.b.s.arr[i][j].sub`, inherited base-class
// struct fields, and static class-handle / static struct chains).

#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::frontend::CompileOptions;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;

std::string RunAndCapture(std::string_view src, std::string_view filename) {
  CompileOptions copts;
  auto design = svpp::frontend::CompileString(std::string(filename), std::string(src), copts);
  EXPECT_TRUE(design.has_value()) << (design.has_value() ? "" : design.error().Format());
  if (!design.has_value()) {
    return {};
  }

  Kernel kernel(*design, RunOptions{.max_time = 2000});
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  return res.has_value() ? res->stdout_text : std::string{};
}

TEST(SvppChainedClassStructTest, TwoHopPackedStructReadWrite) {
  constexpr std::string_view kSrc = R"sv(
package two_hop_pkg;
  typedef struct packed {
    logic [15:0] hi;
    logic [15:0] lo;
  } pair_t;

  typedef struct packed {
    logic [63:0] hdr;
    logic [31:0] mid;
    logic [15:0] crc;
  } wide_cfg_t;

  class Inner;
    pair_t     s;
    wide_cfg_t w;
    function new();
      s = '{hi: 16'h1111, lo: 16'h2222};
      w = '{hdr: 64'h0123_4567_89AB_CDEF, mid: 32'hAAAA_5555, crc: 16'h1357};
    endfunction
  endclass

  class Outer;
    Inner b;
    function new();
      b = new();
    endfunction
    function void bump_via_this();
      this.b.s.hi = this.b.s.hi + 16'h0005;
      b.s.lo      = b.s.lo + 16'h000A;
    endfunction
  endclass
endpackage

module top;
  import two_hop_pkg::*;
  initial begin
    automatic Outer a = new();
    if (a.b.s.hi === 16'h1111 && a.b.s.lo === 16'h2222) begin
      $display("INIT_OK");
    end
    a.b.s.lo = 16'hBEEF;
    if (a.b.s.hi === 16'h1111 && a.b.s.lo === 16'hBEEF) begin
      $display("WRITE_LO_OK");
    end
    a.b.s.hi = 16'hCAFE;
    if (a.b.s.hi === 16'hCAFE && a.b.s.lo === 16'hBEEF) begin
      $display("WRITE_HI_OK");
    end
    a.bump_via_this();
    if (a.b.s.hi === 16'hCB03 && a.b.s.lo === 16'hBEF9) begin
      $display("THIS_BUMP_OK");
    end
    a.b.w.mid = 32'hDEAD_C0DE;
    a.b.w.crc = 16'h99AA;
    if (a.b.w.hdr === 64'h0123_4567_89AB_CDEF &&
        a.b.w.mid === 32'hDEAD_C0DE &&
        a.b.w.crc === 16'h99AA) begin
      $display("WIDE_2HOP_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "chained_2hop_packed.sv");
  EXPECT_NE(out.find("INIT_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("WRITE_LO_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("WRITE_HI_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("THIS_BUMP_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("WIDE_2HOP_OK"), std::string::npos) << out;
}

TEST(SvppChainedClassStructTest, ThreeHopNestedPackedStructReadWrite) {
  constexpr std::string_view kSrc = R"sv(
package three_hop_pkg;
  typedef struct packed {
    logic signed [7:0] x;
    logic [7:0]        y;
  } sub_t;

  typedef struct packed {
    logic [15:0] tag;
    sub_t        sub;
  } top_s_t;

  class Leaf;
    top_s_t s;
    function new();
      s = '{tag: 16'hA5A5, sub: '{x: -8'sd12, y: 8'h34}};
    endfunction
  endclass

  class Mid;
    Leaf c;
    function new();
      c = new();
    endfunction
  endclass

  class Root;
    Mid b;
    function new();
      b = new();
    endfunction
  endclass
endpackage

module top;
  import three_hop_pkg::*;
  initial begin
    automatic Root a = new();
    automatic Leaf c_alias = a.b.c;
    int sx;

    sx = a.b.c.s.sub.x;
    if (a.b.c.s.tag === 16'hA5A5 && sx == -12 && a.b.c.s.sub.y === 8'h34) begin
      $display("3HOP_INIT_OK");
    end

    a.b.c.s.sub.x = -8'sd7;
    a.b.c.s.sub.y = 8'h7F;
    a.b.c.s.tag   = 16'h5A5A;

    sx = a.b.c.s.sub.x;
    if (a.b.c.s.tag === 16'h5A5A && sx == -7 && a.b.c.s.sub.y === 8'h7F) begin
      $display("3HOP_RW_OK");
    end
    // Verify mutation occurred in-place on the underlying Leaf heap object.
    if (c_alias.s.tag === 16'h5A5A && c_alias.s.sub.x === -8'sd7 &&
        c_alias.s.sub.y === 8'h7F) begin
      $display("3HOP_ALIAS_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "chained_3hop_nested.sv");
  EXPECT_NE(out.find("3HOP_INIT_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("3HOP_RW_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("3HOP_ALIAS_OK"), std::string::npos) << out;
}

TEST(SvppChainedClassStructTest, ChainedClassStructMultiDimUnpackedArray) {
  constexpr std::string_view kSrc = R"sv(
package md_arr_pkg;
  typedef struct packed {
    logic [7:0] code;
    logic [7:0] flags;
  } cell_sub_t;

  typedef struct packed {
    logic [15:0] id;
    cell_sub_t   sub;
  } cell_t;

  typedef struct {
    logic [15:0] hdr;
    cell_t       arr[2][3];
  } grid_s_t;

  class GridOwner;
    grid_s_t s;
    function new();
      s.hdr = 16'h4242;
      for (int r = 0; r < 2; r++) begin
        for (int c = 0; c < 3; c++) begin
          s.arr[r][c].id        = 16'(r * 16 + c);
          s.arr[r][c].sub.code  = 8'(r * 10 + c);
          s.arr[r][c].sub.flags = 8'hF0;
        end
      end
    endfunction
  endclass

  class MidHolder;
    GridOwner b;
    function new();
      b = new();
    endfunction
  endclass

  class TopHolder;
    MidHolder m;
    function new();
      m = new();
    endfunction
  endclass
endpackage

module top;
  import md_arr_pkg::*;
  initial begin
    automatic TopHolder top_h = new();
    automatic MidHolder a     = top_h.m;
    automatic bit ok_dyn      = 1'b1;

    // Static-index 2-hop write & read.
    a.b.s.arr[1][2].sub.code  = 8'hAB;
    a.b.s.arr[1][2].sub.flags = 8'h3C;
    if (a.b.s.hdr === 16'h4242 &&
        a.b.s.arr[1][2].id === 16'h0012 &&
        a.b.s.arr[1][2].sub.code === 8'hAB &&
        a.b.s.arr[1][2].sub.flags === 8'h3C &&
        a.b.s.arr[0][1].sub.code === 8'd1) begin
      $display("STATIC_MD_2HOP_OK");
    end

    // Dynamic-index 2-hop writes & 3-hop reads.
    for (int i = 0; i < 2; i++) begin
      for (int j = 0; j < 3; j++) begin
        a.b.s.arr[i][j].sub.code = 8'(100 + i * 10 + j);
        top_h.m.b.s.arr[i][j].id = 16'(200 + i * 10 + j);
      end
    end
    for (int i = 0; i < 2; i++) begin
      for (int j = 0; j < 3; j++) begin
        if (top_h.m.b.s.arr[i][j].sub.code !== 8'(100 + i * 10 + j) ||
            a.b.s.arr[i][j].id !== 16'(200 + i * 10 + j)) begin
          ok_dyn = 1'b0;
        end
      end
    end
    if (ok_dyn && top_h.m.b.s.hdr === 16'h4242) begin
      $display("DYNAMIC_MD_3HOP_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "chained_multidim_array.sv");
  EXPECT_NE(out.find("STATIC_MD_2HOP_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("DYNAMIC_MD_3HOP_OK"), std::string::npos) << out;
}

TEST(SvppChainedClassStructTest, InheritedBaseStructAndStaticHandleChains) {
  constexpr std::string_view kSrc = R"sv(
package inherit_static_pkg;
  typedef struct packed {
    logic [15:0] hi;
    logic [15:0] lo;
  } reg32_t;

  class BaseLeaf;
    reg32_t s;
    static reg32_t static_s;
    function new();
      s = '{hi: 16'h1000, lo: 16'h0001};
    endfunction
  endclass

  class DerivedLeaf extends BaseLeaf;
    int extra;
    function new();
      super.new();
      extra = 7;
    endfunction
  endclass

  class BaseOuter;
    DerivedLeaf        inst_b;
    static DerivedLeaf static_b;
    function new();
      inst_b = new();
    endfunction
  endclass

  class DerivedOuter extends BaseOuter;
    function new();
      super.new();
    endfunction
  endclass

  class TopWrap;
    DerivedOuter d;
    function new();
      d = new();
    endfunction
  endclass
endpackage

module top;
  import inherit_static_pkg::*;
  initial begin
    automatic TopWrap      w1 = new();
    automatic DerivedOuter d2 = new();
    BaseLeaf     bl;

    // Inherited base-class struct field through 2-hop and 3-hop chains.
    w1.d.inst_b.s.hi = 16'h2345;
    w1.d.inst_b.s.lo = 16'h6789;
    bl = w1.d.inst_b;
    if (w1.d.inst_b.s.hi === 16'h2345 &&
        w1.d.inst_b.s.lo === 16'h6789 &&
        bl.s.hi === 16'h2345 &&
        bl.s.lo === 16'h6789) begin
      $display("INHERITED_STRUCT_OK");
    end

    // Static class-handle field chain (`a.static_b.s.field` and inherited `d2.static_b.s.field`).
    BaseOuter::static_b = new();
    w1.d.static_b.s.hi  = 16'hABCD;
    d2.static_b.s.lo    = 16'hEF01;
    if (BaseOuter::static_b.s.hi === 16'hABCD &&
        BaseOuter::static_b.s.lo === 16'hEF01 &&
        d2.static_b.s.hi === 16'hABCD &&
        w1.d.static_b.s.lo === 16'hEF01) begin
      $display("STATIC_HANDLE_CHAIN_OK");
    end

    // Instance handle -> static struct field chain (`a.b.static_s.field`).
    w1.d.inst_b.static_s.hi = 16'h55AA;
    d2.inst_b.static_s.lo   = 16'hAA55;
    if (BaseLeaf::static_s.hi === 16'h55AA &&
        BaseLeaf::static_s.lo === 16'hAA55 &&
        w1.d.inst_b.static_s.lo === 16'hAA55 &&
        d2.inst_b.static_s.hi === 16'h55AA) begin
      $display("STATIC_STRUCT_CHAIN_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "chained_inherit_static.sv");
  EXPECT_NE(out.find("INHERITED_STRUCT_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("STATIC_HANDLE_CHAIN_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("STATIC_STRUCT_CHAIN_OK"), std::string::npos) << out;
}

TEST(SvppChainedClassStructTest, DerivedStaticScalarShadowingBaseStaticStruct) {
  constexpr std::string_view kSrc = R"sv(
package shadow_static_pkg;
  typedef struct packed {
    logic [15:0] hi;
    logic [15:0] lo;
  } pair_t;

  class Base;
    static pair_t s;
  endclass

  class DerivedInt extends Base;
    static int s;
  endclass

  class DerivedBit extends Base;
    static bit s;
  endclass

  class Wrap;
    DerivedInt di;
    DerivedBit db;
    function new();
      di = new();
      db = new();
    endfunction
  endclass
endpackage

module top;
  import shadow_static_pkg::*;
  initial begin
    automatic Wrap w = new();
    Base::s       = '{hi: 16'h1234, lo: 16'h5678};
    DerivedInt::s = 32'hABCD_EF01;
    DerivedBit::s = 1'b1;

    // Shadowing derived static scalars must NOT resolve to Base::s's struct layout.
    DerivedInt::s.hi = 16'h9999;
    w.di.s.hi        = 16'h8888;
    DerivedBit::s.lo = 16'h0000;
    w.db.s.lo        = 16'h0000;

    if (Base::s.hi === 16'h1234 && Base::s.lo === 16'h5678 &&
        DerivedInt::s === 32'hABCD_EF01 && DerivedBit::s === 1'b1 &&
        DerivedInt::s.hi !== 16'hABCD && w.di.s.hi !== 16'hABCD &&
        DerivedBit::s.lo !== 16'h0001 && w.db.s.lo !== 16'h0001) begin
      $display("STATIC_SHADOW_ISOLATED_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "chained_static_shadow.sv");
  EXPECT_NE(out.find("STATIC_SHADOW_ISOLATED_OK"), std::string::npos) << out;
}

}  // namespace
