// Copyright (c) 2026 Mayur Kubavat. All rights reserved.
// IEEE 1800-2023 §7.2 / §8.2: Chained class-handle -> struct-member access
// (`a.b.s.field`, `a.b.c.s.sub.x`, `a.b.s.arr[i][j].sub`, inherited base-class
// struct fields, and static class-handle / static struct chains).

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/checkpoint.hpp"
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

// IEEE 1800-2023 §8.12: Shallow object copy (`new a`) aliases class handles while
// deep-cloning value-semantic containers (nested queues/assoc arrays and containers
// embedded inside unpacked structs, both on `new a` and struct assignment `c.s = a.s`).
TEST(SvppChainedClassStructTest, ShallowCopyDeepClonesEmbeddedStructAndNestedContainers) {
  constexpr std::string_view kSrc = R"sv(
module tb;
  class Leaf;
    int v;
    function new(int x); v = x; endfunction
  endclass

  typedef struct {
    int tag;
    int q[$];
    int da[];
  } u_pkt_t;

  class Holder;
    Leaf    leaf;
    Leaf    leaf_q[$];
    int     q[$];
    int     da[];
    int     q2[$][$];
    int     aa[string][$];
    u_pkt_t s;
    function new();
      automatic Leaf l0 = new(30);
      leaf = new(10);
      leaf_q.push_back(l0);
      q = '{1, 2};
      da = new[2]('{3, 4});
      q2 = '{'{5, 6}};
      aa["k"].push_back(70);
      aa["k"].push_back(71);
      s.tag = 7;
      s.q = '{11, 12};
      s.da = new[2]('{13, 14});
    endfunction
  endclass

  initial begin
    automatic Holder a = new();
    automatic Holder b = new a;
    automatic Holder c = new();

    b.leaf.v = 20;
    b.leaf_q[0].v = 40;
    begin
      automatic Leaf l1 = new(50);
      b.leaf_q.push_back(l1);
    end
    b.q.push_back(99);
    b.da[0] = 99;
    b.q2[0].push_back(88);
    b.aa["k"].push_back(72);
    b.s.tag = 77;
    b.s.q.push_back(99);
    b.s.da[0] = 99;

    c.s = a.s;
    c.s.q.push_back(55);
    c.s.da[0] = 56;

    if (a.leaf.v === 20 && a.leaf_q.size() === 1 && a.leaf_q[0].v === 40 &&
        b.leaf_q.size() === 2 &&
        a.q.size() === 2 && a.da[0] === 3 &&
        a.q2[0].size() === 2 && a.aa["k"].size() === 2 && b.aa["k"].size() === 3 &&
        a.s.tag === 7 && a.s.q.size() === 2 && a.s.da[0] === 13 &&
        b.s.q.size() === 3 && b.s.da[0] === 99 &&
        c.s.q.size() === 3 && c.s.da[0] === 56) begin
      $display("P1_2A_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "p1_2a_shallow_deep_copy.sv");
  EXPECT_NE(out.find("P1_2A_OK"), std::string::npos) << out;
}

// IEEE 1800-2023 §8.25 / §8.25.1: Parameterized base-class static properties share
// storage across default specialization (`extends Base`, `Base#(1)`, `Base#()`), stay
// isolated across distinct specializations (`Base#(2)`), and bare `Base::` inside `Base#(N)`
// targets the current specialization while `Base#()::` targets the default specialization.
TEST(SvppChainedClassStructTest, ParameterizedBaseClassStaticStorageAndSelfScope) {
  constexpr std::string_view kSrc = R"sv(
module tb;
  class Base #(int N = 1);
    static int cnt = N * 10;
    static function void bump_self();
      Base::cnt = Base::cnt + 1;
    endfunction
    static function void bump_default();
      Base#()::cnt = Base#()::cnt + 5;
    endfunction
  endclass

  class D_def extends Base;
  endclass

  class D1 extends Base#(1);
  endclass

  class D2 extends Base#(2);
  endclass

  initial begin
    if (D1::cnt === 10 && D2::cnt === 20 && D_def::cnt === 10) begin
      D1::cnt = 100;
      D2::bump_self();
      D2::bump_default();
      if (D_def::cnt === 105 && Base#(1)::cnt === 105 && D1::cnt === 105 && D2::cnt === 21) begin
        $display("P1_2B_OK");
      end
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "p1_2b_param_static.sv");
  EXPECT_NE(out.find("P1_2B_OK"), std::string::npos) << out;
}

// IEEE 1800-2023 §8.15 / §8.17 / §8.20: Derived inline `= new()` initializers run strictly
// after `super.new()`, non-virtual methods bind statically (including in constructors and on
// base handles), and overridden `virtual` methods remain virtual even when omitting `virtual`.
TEST(SvppChainedClassStructTest, CtorInitOrderAndVirtualVsNonVirtualDispatch) {
  constexpr std::string_view kSrc = R"sv(
module tb;
  int child_ctor_count = 0;

  class Child;
    function new();
      child_ctor_count++;
    endfunction
  endclass

  class Base;
    int seen_virt_dval = -1;
    int seen_child_null = -1;
    int seen_child_cnt = -1;
    int seen_nv = -1;

    function int nv_id();
      return 1;
    endfunction

    virtual function int v_id();
      return 10;
    endfunction

    virtual function void on_ctor();
    endfunction

    function new();
      seen_nv = nv_id();
      on_ctor();
    endfunction
  endclass

  class Derived extends Base;
    int   d_val = 77;
    Child ch    = new();

    function int nv_id();
      return 2;
    endfunction

    // Omit `virtual` keyword: must still inherit virtual dispatch per IEEE §8.20.
    function int v_id();
      return 20;
    endfunction

    virtual function void on_ctor();
      seen_virt_dval  = d_val;
      seen_child_null = (ch == null) ? 1 : 0;
      seen_child_cnt  = child_ctor_count;
    endfunction

    function new();
      super.new();
    endfunction
  endclass

  class Leaf extends Derived;
    function int v_id();
      return 30;
    endfunction
  endclass

  initial begin
    automatic Derived d = new();
    automatic Base    b = d;
    automatic int     cnt_after_d = child_ctor_count;
    automatic Leaf    lf = new();
    automatic Derived l_as_d = lf;
    if (d.seen_nv === 1 && d.seen_virt_dval === 0 &&
        d.seen_child_null === 1 && d.seen_child_cnt === 0 &&
        d.d_val === 77 && d.ch != null && cnt_after_d === 1 && child_ctor_count === 2 &&
        b.nv_id() === 1 && d.nv_id() === 2 &&
        b.v_id() === 20 && l_as_d.v_id() === 30) begin
      $display("P1_2C_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "p1_2c_ctor_virtual_dispatch.sv");
  EXPECT_NE(out.find("P1_2C_OK"), std::string::npos) << out;
}

// IEEE 1800-2023 §8.18 / §8.25: Same specialization may access `local` members of peers,
// while distinct specializations (`Box#(1)` vs `Box#(2)`) must be rejected at compile time.
TEST(SvppChainedClassStructTest, LocalVisibilityIsolatedAcrossSpecializations) {
  constexpr std::string_view kPositive = R"sv(
module tb;
  class Box #(int N = 1);
    local int secret;
    function new(int v); secret = v; endfunction
    function int read_same(Box#(N) peer);
      return peer.secret;
    endfunction
  endclass

  initial begin
    automatic Box#(1) a = new(11);
    automatic Box#(1) b = new(12);
    automatic Box#(2) c = new(42);
    automatic Box#(2) d = new(43);
    if (a.read_same(b) === 12 && c.read_same(d) === 43) begin
      $display("P1_2D_POS_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kPositive, "p1_2d_positive.sv");
  EXPECT_NE(out.find("P1_2D_POS_OK"), std::string::npos) << out;

  constexpr std::string_view kNegative = R"sv(
module tb;
  class Box #(int N = 1);
    local int secret;
    function new(int v); secret = v; endfunction
    function int steal_from_two(Box#(2) other);
      return other.secret;
    endfunction
  endclass

  initial begin
    automatic Box#(1) b1 = new(11);
    automatic Box#(2) b2 = new(42);
    $display("%0d", b1.steal_from_two(b2));
  end
endmodule
)sv";

  CompileOptions copts;
  auto res = svpp::frontend::CompileString("p1_2d_negative.sv", std::string(kNegative), copts);
  ASSERT_FALSE(res.has_value());
  EXPECT_NE(res.error().message.find("cannot access local member"), std::string::npos)
      << res.error().message;
}

// IEEE 1800-2023 §12.7.3 (P1-3a): Multi-dim foreach on const arrays, mixed packed/unpacked,
// struct-field 2D arrays, fixed+dynamic inner arrays, local 2D fixed arrays, and fail-closed
// dimension-count checks.
TEST(SvppChainedClassStructTest, ForeachMultiDimConstStructAndFixedDynamic) {
  constexpr std::string_view kPositive = R"sv(
module tb;
  typedef struct {
    int a[2:1][0:1];
  } st_t;

  localparam logic [0:3] LUT [0:1] = '{4'b1010, 4'b0101};

  logic [0:3] mixed [2:1];
  int fd [2:1][];
  st_t s;

  initial begin
    int la[2:1][3:2];
    automatic int sum_lut = 0;
    automatic int sum_mixed = 0;
    automatic int sum_st = 0;
    automatic int sum_fd = 0;
    automatic int sum_la = 0;
    automatic int order_ok = 1;
    automatic int prev_i = 99;

    mixed[2] = 4'b1001;
    mixed[1] = 4'b0110;
    foreach (mixed[i, j]) begin
      if (i > prev_i) order_ok = 0;
      prev_i = i;
      sum_mixed += mixed[i][j] * (i * 10 + j);
    end

    foreach (LUT[i, b]) sum_lut += LUT[i][b] * (i * 10 + b);

    s.a[2][0] = 1; s.a[2][1] = 2; s.a[1][0] = 4; s.a[1][1] = 8;
    foreach (s.a[i, j]) sum_st += s.a[i][j];

    fd[2] = new[2]; fd[2][0] = 3; fd[2][1] = 7;
    fd[1] = new[0];
    foreach (fd[i, j]) sum_fd += fd[i][j] * i;

    la[2][3] = 10; la[2][2] = 20; la[1][3] = 30; la[1][2] = 40;
    foreach (la[i, j]) sum_la += la[i][j];

    if (order_ok == 1 && sum_mixed == 66 && sum_lut == 26 &&
        sum_st == 15 && sum_fd == 20 && sum_la == 100) begin
      $display("P1_3A_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kPositive, "p1_3a_foreach.sv");
  EXPECT_NE(out.find("P1_3A_OK"), std::string::npos) << out;

  constexpr std::string_view kTooManyConst = R"sv(
module tb;
  localparam logic [0:3] LUT [0:1] = '{4'b1010, 4'b0101};
  initial begin
    foreach (LUT[i, j, k]) $display("%0d %0d %0d", i, j, k);
  end
endmodule
)sv";
  CompileOptions copts;
  auto r1 = svpp::frontend::CompileString("p1_3a_neg_const.sv", std::string(kTooManyConst), copts);
  ASSERT_FALSE(r1.has_value());

  constexpr std::string_view kTooManyStruct = R"sv(
module tb;
  typedef struct { int a[2:1][0:1]; } st_t;
  st_t s;
  initial begin
    foreach (s.a[i, j, k]) $display("%0d %0d %0d", i, j, k);
  end
endmodule
)sv";
  auto r2 =
      svpp::frontend::CompileString("p1_3a_neg_struct.sv", std::string(kTooManyStruct), copts);
  ASSERT_FALSE(r2.has_value());
}

// IEEE 1800-2023 §7.5 / §7.10 (P1-3b): Dynamic array / queue copy & resize for class handles,
// mixed 4-state/2-state structs, strings, and deep-cloning nested containers on push/index write.
TEST(SvppChainedClassStructTest, DynArrayAndQueueResizeCopyAndNestedNoAlias) {
  constexpr std::string_view kSrc = R"sv(
module tb;
  class Box;
    int id;
    function new(int i); id = i; endfunction
  endclass

  typedef struct {
    logic [7:0] tag;
    int         val;
  } rec_t;

  initial begin
    automatic Box c1 = new(10), c2 = new(20);
    automatic Box q[$] = '{c1, c2};
    automatic Box da[];
    automatic rec_t rda[];
    automatic string sda[];
    automatic int q2[$][$];
    automatic int da2[][];
    automatic int src[$] = '{1, 2};
    automatic int dsrc[] = '{5, 6};

    da = q;
    da[0].id = 99;
    da = new[3](da);

    rda = new[1];
    rda[0].tag = 8'hA5; rda[0].val = 7;
    rda = new[2](rda);

    sda = new[1]; sda[0] = "hi";
    sda = new[2](sda);

    q2.push_back(src);
    src.push_back(3);
    q2[0] = src;
    src.push_back(4);

    da2 = new[1];
    da2[0] = dsrc;
    dsrc[0] = 99;

    if (q[0].id == 99 && da.size() == 3 && da[1].id == 20 && da[2] == null && q.size() == 2 &&
        rda[0].tag === 8'hA5 && rda[0].val == 7 && rda[1].tag === 8'hxx && rda[1].val == 0 &&
        sda[0] == "hi" && sda[1] == "" &&
        q2[0].size() == 3 && da2[0][0] == 5) begin
      $display("P1_3B_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "p1_3b_dynarray_queue.sv");
  EXPECT_NE(out.find("P1_3B_OK"), std::string::npos) << out;
}

// IEEE 1800-2023 §7.12 / §8.14 (P1-3c): Class property shadowing of module-level arrays,
// bare array methods on class properties, iterator isolation from caller `item`, and
// preservation of caller-local side effects inside `with (expr)`.
TEST(SvppChainedClassStructTest, ArrayMethodWithScopeClassShadowingAndSideEffects) {
  constexpr std::string_view kSrc = R"sv(
module tb;
  typedef struct {
    int val;
  } entry_t;

  byte q[$] = '{8'd1, 8'd2};
  int  iq[$] = '{100, 200};

  class Worker;
    entry_t q[$];
    int iq[$];
    int bias = 5;

    function bit check_elem(int v, int idx);
      return (v + bias) > (idx * 10);
    endfunction

    function int bump_and_check(ref int counter, int v);
      counter++;
      return (v > 3);
    endfunction

    function int run_test();
      int item = 777;
      int visited = 0;
      entry_t hits[$];
      int idx_hits[$];
      int s;
      int bare_s;
      q.push_back('{val: 1});
      q.push_back('{val: 4});
      q.push_back('{val: 20});
      iq.push_back(3);
      iq.push_back(7);

      hits = q.find() with (check_elem(item.val, item.index));
      if (hits.size() != 2 || hits[0].val != 1 || hits[1].val != 20) return 1;
      if (item != 777) return 2;

      idx_hits = q.find_index(e) with (e.val + bias == 9 && e.index == 1);
      if (idx_hits.size() != 1 || idx_hits[0] != 1) return 3;

      s = q.sum() with (item.val);
      if (s != 25) return 4;

      bare_s = iq.sum;
      if (bare_s != 10) return 5;

      hits = q.find() with (bump_and_check(visited, item.val));
      if (visited != 3 || hits.size() != 2 || item != 777) return 6;
      return 0;
    endfunction
  endclass

  initial begin
    automatic Worker w = new();
    if (w.run_test() == 0) $display("P1_3C_OK");
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "p1_3c_array_methods_scope.sv");
  EXPECT_NE(out.find("P1_3C_OK"), std::string::npos) << out;
}

// IEEE 1800-2023 §7.8-§7.9 (P1-3d): Associative array integral key width/sign normalization,
// unsigned key ordering (`int unsigned` & `longint unsigned`), 4-state/string missing-key
// defaults, and `default:` literal propagation.
TEST(SvppChainedClassStructTest, AssocArrayKeyNormalizationDefaultsAndLiterals) {
  constexpr std::string_view kSrc = R"sv(
module tb;
  initial begin
    automatic int aa_u8[bit [7:0]];
    automatic int aa_u32[int unsigned];
    automatic int aa_u64[longint unsigned];
    automatic logic [7:0] aa_4s[string];
    automatic string aa_str[int];
    automatic string aa_def[int];
    automatic int unsigned k_u32;
    automatic longint unsigned k_u64;
    automatic byte b_neg = -8'sd1;
    automatic bit ok64 = 1'b0;

    aa_u8[8'hFF] = 11;
    aa_u32[32'hFFFF_FFFF] = 22;
    aa_u32[0] = 33;
    aa_u64[64'hFFFF_FFFF_FFFF_FFFF] = 44;
    aa_u64[64'd0] = 55;
    if (aa_u64.first(k_u64) && k_u64 == 64'd0 &&
        aa_u64.next(k_u64) && k_u64 == 64'hFFFF_FFFF_FFFF_FFFF) begin
      ok64 = 1'b1;
    end

    aa_def = '{1: "ok", default: "fallback"};

    if (aa_u8.exists(b_neg) && aa_u8[b_neg] == 11 && aa_u8[9'h1FF] == 11 && aa_u8.num() == 1 &&
        aa_u32[-1] == 22 && aa_u32.first(k_u32) && k_u32 == 0 &&
        ok64 && aa_4s["missing"] === 8'hxx && aa_str[42] == "" &&
        aa_def[1] == "ok" && aa_def[99] == "fallback") begin
      $display("P1_3D_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "p1_3d_assoc_keys_defaults.sv");
  EXPECT_NE(out.find("P1_3D_OK"), std::string::npos) << out;
}

TEST(SvppChainedClassStructTest, ModuleSignalUnpackedStructContainersFreshMutateAndFixedArray) {
  constexpr std::string_view kSrc = R"sv(
module tb;
  typedef struct {
    int q[$];
  } inner_t;

  typedef struct {
    int q[$];
    int aa[string];
    inner_t arr[2];
  } bag_t;

  class Holder;
    bag_t s;
  endclass

  class Junk;
    int payload[4];
  endclass

  bag_t sig_s;
  bag_t sig_s2;
  bag_t q_of_s[$];

  initial begin
    automatic bag_t loc_s;
    automatic Holder h = new();
    automatic Junk j;

    // Fresh handle-0 struct container mutations (signal, local, class field, fixed array inside struct).
    sig_s.q.push_back(11);
    sig_s.aa["k"] = 42;
    sig_s.arr[0].q.push_back(77);
    sig_s.arr[1].q.push_back(88);

    loc_s.q.push_back(7);
    loc_s.aa["x"] = 99;

    h.s.q.push_back(5);
    h.s.aa["c"] = 13;

    // Signal-to-signal deep clone (including fixed-size unpacked array of structs inside struct).
    sig_s2 = sig_s;
    sig_s2.q.push_back(22);
    sig_s2.aa["k"] = 999;
    sig_s2.arr[0].q.push_back(123);

    // Module-level container of unpacked structs must deep-clone embedded containers.
    q_of_s.push_back(sig_s);
    sig_s.q.push_back(33);
    sig_s.arr[1].q.push_back(456);

    // Allocate churn objects so aggressive GC runs and must preserve module-signal struct containers.
    for (int i = 0; i < 16; ++i) begin
      j = new();
    end

    if (sig_s.q.size() == 2 && sig_s.q[0] == 11 && sig_s.q[1] == 33 &&
        sig_s2.q.size() == 2 && sig_s2.q[0] == 11 && sig_s2.q[1] == 22 &&
        sig_s.aa["k"] == 42 && sig_s2.aa["k"] == 999 &&
        sig_s.arr[0].q.size() == 1 && sig_s.arr[0].q[0] == 77 &&
        sig_s2.arr[0].q.size() == 2 && sig_s2.arr[0].q[1] == 123 &&
        q_of_s[0].q.size() == 1 && q_of_s[0].q[0] == 11 &&
        q_of_s[0].arr[1].q.size() == 1 && q_of_s[0].arr[1].q[0] == 88 &&
        loc_s.q.size() == 1 && loc_s.q[0] == 7 && loc_s.aa["x"] == 99 &&
        h.s.q.size() == 1 && h.s.q[0] == 5 && h.s.aa["c"] == 13) begin
      $display("MF123_OK");
    end
  end
endmodule
)sv";

  CompileOptions copts;
  auto design = svpp::frontend::CompileString("mf123_sig_struct.sv", std::string(kSrc), copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design, RunOptions{.max_time = 2000, .hvl_gc_threshold = 4});
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("MF123_OK"), std::string::npos) << res->stdout_text;
}

TEST(SvppChainedClassStructTest, ParamClassEmptySpecNoBareScopesAndUnspecTemplateLocal) {
  // File with ZERO bare `Class::` tokens verifying `Base#()::` resolves default spec,
  // plus unspecialized template body does not false-positive when only `Box#(2)` is instantiated.
  constexpr std::string_view kSrc = R"sv(
module tb;
  class Base #(int N = 1);
    static int cnt = N * 10;
    static function int get_cnt();
      return cnt;
    endfunction
    function int touch_default();
      Base#()::cnt = Base#()::cnt + 1;
      return Base#()::get_cnt();
    endfunction
  endclass

  class Box #(int N = 1);
    local int secret;
    function new(int v);
      secret = v;
    endfunction
    function int peek(Box#(2) other);
      return other.secret;
    endfunction
  endclass

  class Outer #(int N = 1);
    local static int val = N * 100;
    class Inner;
      function int read_outer();
        return val;
      endfunction
    endclass
  endclass

  initial begin
    automatic Base#(2) b2 = new();
    automatic Box#(2) x = new(55);
    automatic Box#(2) y = new(77);
    automatic Outer#(3) o3 = new();
    automatic Outer#(3)::Inner in3 = new();
    automatic int r = b2.touch_default();
    if (r == 11 && Base#(1)::cnt == 11 && Base#(2)::cnt == 20 &&
        x.peek(y) == 77 && o3 != null && in3.read_outer() == 100) begin
      $display("MF45_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "mf45_param_spec_local.sv");
  EXPECT_NE(out.find("MF45_OK"), std::string::npos) << out;
}

TEST(SvppChainedClassStructTest,
     DefaultCtorWithDerivedFieldInitsAndParenlessNonVirtualDefaultArgs) {
  constexpr std::string_view kSrc = R"sv(
module tb;
  class Base;
    int a;
    function new(int x = 10, int y = 20);
      a = x + y;
    endfunction
    function int nv(int k = 7);
      return a + k;
    endfunction
    static function int st(int k = 4);
      return k * 3;
    endfunction
  endclass

  class Derived extends Base;
    int b = 99;
    int c = 1000;
    function new(default);
    endfunction
  endclass

  class GrandDerived extends Derived;
    int d = 5;
    function new(default);
    endfunction
  endclass

  initial begin
    automatic Derived d1 = new();
    automatic Derived d2 = new(1, 2);
    automatic Derived d3 = new(.y(5));
    automatic GrandDerived gd = new(.x(2));
    if (d1.a == 30 && d1.b == 99 && d1.c == 1000 &&
        d2.a == 3 && d2.b == 99 &&
        d3.a == 15 && d3.b == 99 &&
        gd.a == 22 && gd.b == 99 && gd.d == 5 &&
        d1.nv == 37 && d2.nv == 10 && d1.st == 12) begin
      $display("MF6_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "mf6_default_ctor_parenless_nv.sv");
  EXPECT_NE(out.find("MF6_OK"), std::string::npos) << out;
}

TEST(SvppChainedClassStructTest, CheckpointV5ContainerMetadataRoundTrip) {
  constexpr std::string_view kSrc = R"sv(
module tb;
  typedef struct {
    int q[$];
  } box_t;

  int aa_u[int unsigned];
  logic [7:0] aa_4s[bit [7:0]];
  box_t qb[$];

  initial begin
    int unsigned k;
    box_t b;
    aa_u[32'hFFFF_FFFF] = 10;
    aa_u[32'd0] = 20;
    aa_4s[8'h01] = 8'hA5;
    b.q.push_back(42);
    qb.push_back(b);
    #10;
    b.q.push_back(99);
    if (aa_u.first(k) && k == 32'd0 &&
        aa_u.next(k) && k == 32'hFFFF_FFFF &&
        aa_4s[8'h02] === 8'hxx &&
        qb[0].q.size() == 1 && qb[0].q[0] == 42) begin
      $display("MF7_CKPT_OK");
    end
  end
endmodule
)sv";

  auto design = svpp::frontend::CompileString("mf7_ckpt_v5.sv", std::string(kSrc));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const auto tmp_path = std::filesystem::temp_directory_path() / "svpp_mf7_v5_container_meta.ckpt";
  std::error_code ec;
  std::filesystem::remove(tmp_path, ec);
  {
    Kernel k1(*design);
    ASSERT_TRUE(k1.RunUntil(5).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(tmp_path).has_value());
  }
  auto meta = svpp::sim::InspectCheckpoint(tmp_path);
  ASSERT_TRUE(meta.has_value()) << meta.error().Format();
  EXPECT_EQ(meta->version, 6u);
  {
    Kernel k2(*design);
    ASSERT_TRUE(k2.LoadCheckpoint(tmp_path).has_value());
    auto res = k2.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("MF7_CKPT_OK"), std::string::npos) << res->stdout_text;
  }
  std::filesystem::remove(tmp_path, ec);
}

TEST(SvppChainedClassStructTest, AssocSignedWideningPkgParamKeyForeachUnsignedAndWithFork) {
  constexpr std::string_view kSrc = R"sv(
package key_pkg;
  localparam int W = 8;
endpackage

module tb;
  int aa_u64[longint unsigned];
  int aa_u32[int unsigned];
  int aa_pkg[bit [key_pkg::W-1:0]];
  int q[$] = '{10, 20, 30};
  int spawned = 0;

  function int bump_and_fork(int x, inout int acc);
    acc = acc + x;
    fork
      begin
        #1;
        spawned++;
      end
    join_none
    return x > 10;
  endfunction

  initial begin
    automatic byte b_neg = -1;
    automatic int unsigned u32_sum = 0;
    automatic int unsigned u32_bits = 0;
    automatic int pkg_bits = 0;
    automatic int acc = 0;
    automatic int matched[$];
    automatic bit u32_all_pos = 1'b1;

    // MF-8: signed->unsigned widening (-1 -> 64'hFFFF_FFFF_FFFF_FFFF, byte'(-1) -> 32'hFFFF_FFFF).
    aa_u64[-1] = 11;
    aa_u32[b_neg] = 22;
    aa_u32[32'd1] = 33;

    // MF-9: package-scoped param in bit-vector assoc key (`bit [key_pkg::W-1:0]`).
    aa_pkg[9'h1AB] = 77;

    // MF-10: `foreach` loop var preserves unsigned width (`int unsigned` / `bit [7:0]`).
    foreach (aa_u32[k]) begin
      u32_bits = $bits(k);
      if (k < 0) u32_all_pos = 1'b0;
      u32_sum += aa_u32[k];
    end
    foreach (aa_pkg[pk]) begin
      pkg_bits = $bits(pk);
    end

    // MF-11: `with (expr)` spawning `fork..join_none` reallocates `procs` without UAF,
    // including a subsequent call in the same expression before returning to statement loop.
    matched = q.find with (bump_and_fork(item, acc));
    begin
      automatic int combo = (q.sum with (bump_and_fork(item, acc))) + bump_and_fork(1, acc);
      if (combo != 2) acc = -999;
    end
    #5;

    if (aa_u64[64'hFFFF_FFFF_FFFF_FFFF] == 11 &&
        aa_u32[32'hFFFF_FFFF] == 22 &&
        aa_pkg[8'hAB] == 77 && aa_pkg.num() == 1 &&
        u32_all_pos && u32_bits == 32 && u32_sum == 55 &&
        pkg_bits == 8 &&
        matched.size() == 2 && acc == 121 && spawned == 7) begin
      $display("MF891011_OK");
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "mf891011_assoc_foreach_with_fork.sv");
  EXPECT_NE(out.find("MF891011_OK"), std::string::npos) << out;
}

TEST(SvppChainedClassStructTest, ProcessTemplateWholeArrayCopyAndInferHvlKindFallback) {
  constexpr std::string_view kSrc = R"sv(
module array_worker (
  input logic clk
);
  logic       sel_x;
  logic [7:0] src_sig;
  logic [7:0] src_arr    [0:3];
  bit   [7:0] src_arr_2s [0:3];
  logic [7:0] comb_4s    [0:3];
  bit   [7:0] comb_2s    [0:3];
  logic [7:0] ff_4s      [0:3];
  bit   [7:0] ff_2s      [0:3];
  logic [7:0] tern_sig;
  logic [7:0] tern_arr;
  logic       eq_flag;

  // (a1) Blocking whole-array copies (4-state & 2-state) under ProcessTemplate.
  always_comb begin
    comb_4s = src_arr;
    comb_2s = src_arr_2s;
  end

  // (a2) Non-blocking whole-array copies (4-state & 2-state) under ProcessTemplate.
  always_ff @(posedge clk) begin
    ff_4s <= src_arr;
    ff_2s <= src_arr_2s;
  end

  // (b) Unknown-condition ternary mixing templated SignalReadExpr / ArrayReadExpr with
  //     constants so ResolveReceiverHvlKind falls through to InferReceiverHvlKind.
  always_comb begin
    tern_sig = sel_x ? src_sig    : 8'hA5;
    tern_arr = sel_x ? src_arr[0] : 8'h5A;
    eq_flag  = ((sel_x ? src_sig : 8'hA5) == (sel_x ? src_arr[0] : 8'hA5));
  end
endmodule

module top;
  logic clk = 1'b0;

  array_worker u0 (.clk(clk));
  array_worker u1 (.clk(clk));
  array_worker u2 (.clk(clk));

  initial begin
    u0.sel_x         = 1'bx;
    u0.src_sig       = 8'hA5;
    u0.src_arr[0]    = 8'hA5;
    u0.src_arr[1]    = 8'b101x_z010;
    u0.src_arr[2]    = 8'bxxxx_1111;
    u0.src_arr[3]    = 8'h11;
    u0.src_arr_2s[0] = 8'hA5;
    u0.src_arr_2s[1] = 8'b1010_0010;
    u0.src_arr_2s[2] = 8'b0000_1111;
    u0.src_arr_2s[3] = 8'h11;

    u1.sel_x         = 1'bx;
    u1.src_sig       = 8'hF0;
    u1.src_arr[0]    = 8'h0F;
    u1.src_arr[1]    = 8'bzzzz_1010;
    u1.src_arr[2]    = 8'b0101_xxxx;
    u1.src_arr[3]    = 8'h22;
    u1.src_arr_2s[0] = 8'h0F;
    u1.src_arr_2s[1] = 8'b0000_1010;
    u1.src_arr_2s[2] = 8'b0101_0000;
    u1.src_arr_2s[3] = 8'h22;

    u2.sel_x         = 1'b1;
    u2.src_sig       = 8'h3C;
    u2.src_arr[0]    = 8'h3C;
    u2.src_arr[1]    = 8'h77;
    u2.src_arr[2]    = 8'h88;
    u2.src_arr[3]    = 8'h99;
    u2.src_arr_2s[0] = 8'h3C;
    u2.src_arr_2s[1] = 8'h77;
    u2.src_arr_2s[2] = 8'h88;
    u2.src_arr_2s[3] = 8'h99;

    #1;
    if (u0.comb_4s[0] === 8'hA5 && u0.comb_4s[1] === 8'b101x_z010 &&
        u0.comb_4s[2] === 8'bxxxx_1111 && u0.comb_4s[3] === 8'h11 &&
        u0.comb_2s[0] === 8'hA5 && u0.comb_2s[1] === 8'b1010_0010 &&
        u0.comb_2s[2] === 8'b0000_1111 && u0.comb_2s[3] === 8'h11 &&
        u1.comb_4s[0] === 8'h0F && u1.comb_4s[1] === 8'bzzzz_1010 &&
        u1.comb_4s[2] === 8'b0101_xxxx && u1.comb_4s[3] === 8'h22 &&
        u1.comb_2s[0] === 8'h0F && u1.comb_2s[1] === 8'b0000_1010 &&
        u1.comb_2s[2] === 8'b0101_0000 && u1.comb_2s[3] === 8'h22 &&
        u2.comb_4s[3] === 8'h99 && u2.comb_2s[3] === 8'h99) begin
      $display("TMPL_COMB_OK");
    end

    if (u0.tern_sig === 8'hA5 && u0.tern_arr === 8'bxxxx_xxxx && u0.eq_flag === 1'b1 &&
        u1.tern_sig === 8'b1x1x_0x0x && u1.tern_arr === 8'b0x0x_1x1x && u1.eq_flag === 1'bx &&
        u2.tern_sig === 8'h3C && u2.tern_arr === 8'h3C && u2.eq_flag === 1'b1) begin
      $display("TMPL_HVL_FALLBACK_OK");
    end

    #4 clk = 1'b1;
    #1;
    if (u0.ff_4s[0] === 8'hA5 && u0.ff_4s[1] === 8'b101x_z010 &&
        u0.ff_4s[2] === 8'bxxxx_1111 && u0.ff_4s[3] === 8'h11 &&
        u0.ff_2s[0] === 8'hA5 && u0.ff_2s[1] === 8'b1010_0010 &&
        u0.ff_2s[2] === 8'b0000_1111 && u0.ff_2s[3] === 8'h11 &&
        u1.ff_4s[0] === 8'h0F && u1.ff_4s[1] === 8'bzzzz_1010 &&
        u1.ff_4s[2] === 8'b0101_xxxx && u1.ff_4s[3] === 8'h22 &&
        u1.ff_2s[0] === 8'h0F && u1.ff_2s[1] === 8'b0000_1010 &&
        u1.ff_2s[2] === 8'b0101_0000 && u1.ff_2s[3] === 8'h22 &&
        u2.ff_4s[3] === 8'h99 && u2.ff_2s[3] === 8'h99) begin
      $display("TMPL_FF_OK");
    end
  end
endmodule
)sv";

  CompileOptions copts;
  auto design = svpp::frontend::CompileString("tmpl_whole_array_hvl.sv", std::string(kSrc), copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const auto stats = design->ComputeIrMemoryStats();
  EXPECT_GE(stats.unique_process_templates, 3u);
  EXPECT_GE(stats.templated_processes, 9u);

  Kernel kernel(*design, RunOptions{.max_time = 2000});
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("TMPL_COMB_OK"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("TMPL_HVL_FALLBACK_OK"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("TMPL_FF_OK"), std::string::npos) << res->stdout_text;
}

TEST(SvppChainedClassStructTest, ForeachChainedMemberIndexAndNestedIndexedReceivers) {
  constexpr std::string_view kSrc = R"sv(
package foreach_chain_pkg;
  class Opnd;
    int fields[$];
    function new(int a, int b);
      fields.push_back(a);
      fields.push_back(b);
    endfunction
  endclass

  class Form;
    Opnd opnds[$];
  endclass

  typedef struct {
    int fields[3];
  } opnd_s_t;

  typedef struct {
    opnd_s_t opnds[2];
  } form_s_t;

  class StructHolder;
    opnd_s_t opnds[2];
  endclass

  class ArrProvider #(int W = 4);
    typedef int arr_q_t[$];
    static int call_count = 0;
    static function arr_q_t get_arr();
      arr_q_t r;
      call_count++;
      for (int i = 0; i < W; i++) r.push_back((i + 1) * 10);
      return r;
    endfunction
  endclass
endpackage

module top;
  import foreach_chain_pkg::*;

  string cat_names[int];
  string cat_list[int][$];
  string fixed_names[3];
  int    inst_kind[2];
  form_s_t sforms[2];

  initial begin
    automatic Form forms[$];
    automatic StructHolder holders[$];
    automatic int q[$] = '{10, 20, 30, 40, 50};
    automatic logic [7:0] vec = 8'b1010_0000;
    automatic int cls_sum = 0;
    automatic int str_sum = 0;
    automatic int mix_sum = 0;
    automatic int char_sum = 0;
    automatic int list_cnt = 0;
    automatic int fixed_str_chars = 0;
    automatic int fixed_str_nested = 0;
    automatic int call_sum = 0;
    automatic int slice_sum = 0;
    automatic int vec_ones = 0;

    // 1. Class chain: forms[fi].opnds[k].fields[j]
    begin
      automatic Form f0 = new();
      automatic Form f1 = new();
      automatic Opnd o0 = new(1, 2);
      automatic Opnd o1 = new(3, 4);
      automatic Opnd o2 = new(5, 6);
      f0.opnds.push_back(o0);
      f0.opnds.push_back(o1);
      f1.opnds.push_back(o2);
      forms.push_back(f0);
      forms.push_back(f1);
      foreach (forms[fi])
        foreach (forms[fi].opnds[k])
          foreach (forms[fi].opnds[k].fields[j])
            cls_sum += forms[fi].opnds[k].fields[j];
    end

    // 2. Struct chain: sforms[fi].opnds[k].fields[j]
    for (int fi = 0; fi < 2; fi++)
      for (int k = 0; k < 2; k++)
        for (int j = 0; j < 3; j++)
          sforms[fi].opnds[k].fields[j] = fi * 100 + k * 10 + j + 1;
    foreach (sforms[fi])
      foreach (sforms[fi].opnds[k])
        foreach (sforms[fi].opnds[k].fields[j])
          str_sum += sforms[fi].opnds[k].fields[j];

    // 3. Mixed class -> struct -> fixed array: holders[fi].opnds[k].fields[j]
    begin
      automatic StructHolder h0 = new();
      h0.opnds[0].fields = '{2, 4, 6};
      h0.opnds[1].fields = '{8, 10, 12};
      holders.push_back(h0);
      foreach (holders[fi])
        foreach (holders[fi].opnds[k])
          foreach (holders[fi].opnds[k].fields[j])
            mix_sum += holders[fi].opnds[k].fields[j];
    end

    // 4. Nested indexed receivers: cat_names[inst_kind[i]][b] & cat_list[inst_kind[i]][b]
    cat_names[10] = "AB";
    cat_names[20] = "CDE";
    inst_kind[0] = 10;
    inst_kind[1] = 20;
    for (int i = 0; i < 2; i++)
      foreach (cat_names[inst_kind[i]][b])
        char_sum += int'(cat_names[inst_kind[i]].getc(b));

    cat_list[10].push_back("x");
    cat_list[10].push_back("y");
    cat_list[20].push_back("z");
    for (int i = 0; i < 2; i++)
      foreach (cat_list[inst_kind[i]][b])
        list_cnt += cat_list[inst_kind[i]][b].len();

    // 5. Fixed SimArray of strings: both 2-var [i, b] and indexed [idx][b]
    fixed_names[0] = "hi";
    fixed_names[1] = "sv";
    fixed_names[2] = "!";
    foreach (fixed_names[i, b])
      fixed_str_chars++;
    foreach (fixed_names[0][b])
      fixed_str_nested++;

    // 6. Parameterized class static call receiver + sliced queue + packed slice
    foreach (ArrProvider#(4)::get_arr()[i])
      call_sum += i;
    foreach (q[1:3][i])
      slice_sum += i;
    foreach (vec[7:4][i])
      vec_ones += vec[4 + i];

    // Expected:
    // cls_sum = 1+2+3+4+5+6 = 21
    // str_sum = (1+2+3)+(11+12+13)+(101+102+103)+(111+112+113) = 6+36+306+336 = 684
    // mix_sum = 2+4+6+8+10+12 = 42
    // char_sum = 65+66+67+68+69 = 335
    // list_cnt = 3, fixed_str_chars = 5, fixed_str_nested = 2
    // call_sum = 0+1+2+3 = 6, call_count == 1 (evaluated once!)
    // slice_sum = 0+1+2 = 3, vec_ones = 2
    if (cls_sum == 21 && str_sum == 684 && mix_sum == 42 &&
        char_sum == 335 && list_cnt == 3 &&
        fixed_str_chars == 5 && fixed_str_nested == 2 &&
        call_sum == 6 && ArrProvider#(4)::call_count == 1 &&
        slice_sum == 3 && vec_ones == 2) begin
      $display("FOREACH_CHAINED_OK");
    end else begin
      $display("FAIL cls=%0d str=%0d mix=%0d ch=%0d lst=%0d fsc=%0d fsn=%0d cs=%0d cc=%0d ss=%0d vo=%0d",
               cls_sum, str_sum, mix_sum, char_sum, list_cnt, fixed_str_chars, fixed_str_nested,
               call_sum, ArrProvider#(4)::call_count, slice_sum, vec_ones);
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "foreach_chained_receivers.sv");
  EXPECT_NE(out.find("FOREACH_CHAINED_OK"), std::string::npos) << out;
}

TEST(SvppChainedClassStructTest, ForeachThreeDimAndHigherNestedIterables) {
  constexpr std::string_view kSrc = R"sv(
class Table3D;
  int m[string][string][$];
  int mix[string][int][2];
endclass

module top;
  int f3[2][3][4];
  int mod_m[string][string][$];

  initial begin
    automatic Table3D t = new();
    automatic int q3[$][$][$];
    automatic int da3[][][];
    automatic int f3_flat = 0, f3_nest = 0, f3_omit = 0;
    automatic int q3_flat = 0, q3_nest = 0;
    automatic int da3_flat = 0, da3_nest = 0;
    automatic int mod_flat = 0, mod_nest = 0;
    automatic int cls_flat = 0, cls_nest = 0;
    automatic int mix_flat = 0, mix_omit = 0;

    // 3D fixed array
    for (int a = 0; a < 2; a++)
      for (int b = 0; b < 3; b++)
        for (int c = 0; c < 4; c++)
          f3[a][b][c] = a * 100 + b * 10 + c;
    foreach (f3[a, b, c]) f3_flat += f3[a][b][c];
    foreach (f3[a])
      foreach (f3[a][b])
        foreach (f3[a][b][c])
          f3_nest += f3[a][b][c];
    foreach (f3[, j, ]) f3_omit += j; // 0+1+2 = 3

    // 3D queue
    begin
      automatic int r00[$] = '{1, 2};
      automatic int r01[$] = '{3};
      automatic int r10[$] = '{4, 5, 6};
      automatic int p0[$][$];
      automatic int p1[$][$];
      p0.push_back(r00);
      p0.push_back(r01);
      p1.push_back(r10);
      q3.push_back(p0);
      q3.push_back(p1);
    end
    foreach (q3[a, b, c]) q3_flat += q3[a][b][c];
    foreach (q3[a])
      foreach (q3[a][b])
        foreach (q3[a][b][c])
          q3_nest += q3[a][b][c];

    // 3D dynamic array
    da3 = new[2];
    da3[0] = new[2];
    da3[0][0] = new[2]; da3[0][0][0] = 10; da3[0][0][1] = 20;
    da3[0][1] = new[1]; da3[0][1][0] = 30;
    da3[1] = new[1];
    da3[1][0] = new[2]; da3[1][0][0] = 40; da3[1][0][1] = 50;
    foreach (da3[a, b, c]) da3_flat += da3[a][b][c];
    foreach (da3[a])
      foreach (da3[a][b])
        foreach (da3[a][b][c])
          da3_nest += da3[a][b][c];

    // 3D assoc[string][string][$] as module signal
    mod_m["alu"]["add"].push_back(7);
    mod_m["alu"]["add"].push_back(8);
    mod_m["alu"]["sub"].push_back(9);
    mod_m["lsu"]["ld"].push_back(11);
    foreach (mod_m[cl, k, i]) mod_flat += mod_m[cl][k][i];
    foreach (mod_m[cl])
      foreach (mod_m[cl][k])
        foreach (mod_m[cl][k][i])
          mod_nest += mod_m[cl][k][i];

    // 3D assoc[string][string][$] & mixed assoc[string][int][2] as class fields
    t.m["vec"]["fma"].push_back(100);
    t.m["vec"]["fma"].push_back(200);
    t.m["vec"]["mul"].push_back(300);
    foreach (t.m[cl, k, i]) cls_flat += t.m[cl][k][i];
    foreach (t.m[cl])
      foreach (t.m[cl][k])
        foreach (t.m[cl][k][i])
          cls_nest += t.m[cl][k][i];

    t.mix["a"][1][0] = 5;
    t.mix["a"][1][1] = 6;
    t.mix["b"][2][0] = 7;
    t.mix["b"][2][1] = 8;
    foreach (t.mix[cl, k, i]) mix_flat += t.mix[cl][k][i];
    foreach (t.mix[, , i]) mix_omit += (i + 1); // fixed inner [0:1] -> 1+2 = 3

    if (f3_flat == f3_nest && f3_flat == 1476 && f3_omit == 3 &&
        q3_flat == 21 && q3_nest == 21 &&
        da3_flat == 150 && da3_nest == 150 &&
        mod_flat == 35 && mod_nest == 35 &&
        cls_flat == 600 && cls_nest == 600 &&
        mix_flat == 26 && mix_omit == 3) begin
      $display("FOREACH_3D_OK");
    end else begin
      $display("FAIL f3=%0d/%0d/%0d q3=%0d/%0d da3=%0d/%0d mod=%0d/%0d cls=%0d/%0d mix=%0d/%0d",
               f3_flat, f3_nest, f3_omit, q3_flat, q3_nest, da3_flat, da3_nest,
               mod_flat, mod_nest, cls_flat, cls_nest, mix_flat, mix_omit);
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "foreach_3d_nested.sv");
  EXPECT_NE(out.find("FOREACH_3D_OK"), std::string::npos) << out;

  // Negative check 1: exceeding 3 dimensions must still fail compilation.
  constexpr std::string_view kBadExcess = R"sv(
module top;
  int m[string][string][$];
  initial begin
    foreach (m[a, b, c, d]) $display("%0d", d);
  end
endmodule
)sv";
  auto bad1 = svpp::frontend::CompileString("foreach_3d_excess.sv", std::string(kBadExcess), {});
  EXPECT_FALSE(bad1.has_value());

  // Negative check 2: omitting outer loop var before dynamically-sized inner dim must fail.
  constexpr std::string_view kBadOmit = R"sv(
module top;
  int m[string][string][$];
  initial begin
    foreach (m[, k, i]) $display("%0d", i);
  end
endmodule
)sv";
  auto bad2 = svpp::frontend::CompileString("foreach_3d_omit_dyn.sv", std::string(kBadOmit), {});
  EXPECT_FALSE(bad2.has_value());
}

TEST(ChainedClassStructTest, Nested3DMixedContainerScopingStaticAndPackage) {
  constexpr std::string_view kSrc = R"sv(
package p3d;
  int m[$][][string];
endpackage

module top;
  int sum_proc1 = 0;
  int sum_proc2 = 0;
  int sum_sib = 0;
  int sum_static = 0;
  int sum_pkg = 0;

  function automatic int bump_static_3d(string k, int v);
    static int m[$][][string];
    int total = 0;
    if (m.size() == 0) begin
      automatic int row[][string];
      row = new[2];
      m.push_back(row);
    end
    m[0][1][k] = v;
    foreach (m[a, b, c]) begin
      automatic int cell[string];
      cell = m[a][b];
      total += cell[c];
    end
    return total;
  endfunction

  // Process 1: automatic 3D mixed container named `m` (plus do...while traversal).
  initial begin
    automatic int m[$][][string];
    automatic int row[][string];
    automatic int iter = 0;
    row = new[2];
    m.push_back(row);
    do begin
      m[0][iter]["k"] = (iter + 1) * 10;
      iter++;
    end while (iter < 2);
    foreach (m[a, b, c]) begin
      automatic int cell[string];
      cell = m[a][b];
      sum_proc1 += cell[c];
    end

    // Sibling blocks with same local name `m` and different container types.
    begin
      automatic int m[$][][string];
      automatic int r[][string];
      r = new[1];
      m.push_back(r);
      m[0][0]["x"] = 7;
      foreach (m[a, b, c]) begin
        automatic int cell[string];
        cell = m[a][b];
        sum_sib += cell[c];
      end
    end
    begin
      int m[2][2][2];
      m[1][0][1] = 13;
      sum_sib += m[1][0][1];
    end

    // Static 3D mixed container inside function (persists across calls).
    void'(bump_static_3d("p", 5));
    sum_static = bump_static_3d("q", 8);

    // Package-scope 3D mixed container.
    begin
      automatic int prow[][string];
      prow = new[2];
      p3d::m.push_back(prow);
      p3d::m[0][0]["alpha"] = 100;
      p3d::m[0][1]["beta"] = 200;
      foreach (p3d::m[a, b, c]) begin
        automatic int cell[string];
        cell = p3d::m[a][b];
        sum_pkg += cell[c];
      end
    end
  end

  // Process 2 (declared AFTER Process 1): local `m` with fixed 3D dimensions.
  initial begin
    int m[2][2][2];
    m[0][0][0] = 3;
    m[1][1][1] = 4;
    sum_proc2 = m[0][0][0] + m[1][1][1];
  end

  final begin
    if (sum_proc1 == 30 && sum_proc2 == 7 && sum_sib == 20 &&
        sum_static == 13 && sum_pkg == 300) begin
      $display("NESTED_3D_SCOPED_OK");
    end else begin
      $display("FAIL p1=%0d p2=%0d sib=%0d st=%0d pkg=%0d",
               sum_proc1, sum_proc2, sum_sib, sum_static, sum_pkg);
    end
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "nested_3d_scoped.sv");
  EXPECT_NE(out.find("NESTED_3D_SCOPED_OK"), std::string::npos) << out;
}

}  // namespace
