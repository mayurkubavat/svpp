// =============================================================================
// tests/sim/svpp_rnm_oop_types_test.cpp — IEEE 1800-2023 Custom nettype RNM,
//                                         Parameterized Static Classes, Forward
//                                         typedef class, super.new, Shallow Copy
//                                         & $cast Verification Suite
// =============================================================================

#include <gtest/gtest.h>

#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Result;
using svpp::sim::RunResult;

Result<RunResult> CompileAndRun(const std::string& src,
                                const svpp::frontend::CompileOptions& opts = {}) {
  auto design = svpp::frontend::CompileString("rnm_oop_types_test.sv", src, opts);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design);
  return kernel.Run();
}

// =============================================================================
// 1. Dynamic Multi-Driver Custom nettype Resolution Functions (IEEE §6.6.7)
// =============================================================================

TEST(SvppRnmOopTypesTest, NettypeRnmCompileSema) {
  const auto res = CompileAndRun(R"sv(
package rnm_pkg;
  typedef struct {
    real V;
    real R;
  } thevenin_t;

  function automatic real real_avg(input real drivers[]);
    real acc;
    int i;
    acc = 0.0;
    for (i = 0; i < drivers.size(); i = i + 1) begin
      acc = acc + drivers[i];
    end
    if (drivers.size() > 0) begin
      return acc / $itor(drivers.size());
    end
    return 0.0;
  endfunction

  function automatic thevenin_t thevenin_resolve(input thevenin_t drivers[]);
    thevenin_t out;
    real g_sum, iv_sum, g;
    int i;
    g_sum = 0.0;
    iv_sum = 0.0;
    for (i = 0; i < drivers.size(); i = i + 1) begin
      if (drivers[i].R > 0.0) begin
        g = 1.0 / drivers[i].R;
        g_sum = g_sum + g;
        iv_sum = iv_sum + drivers[i].V * g;
      end
    end
    if (g_sum > 0.0) begin
      out.V = iv_sum / g_sum;
      out.R = 1.0 / g_sum;
    end else begin
      out.V = 0.0;
      out.R = 0.0;
    end
    return out;
  endfunction

  nettype real ravg_net with real_avg;
  nettype thevenin_t thev_net with thevenin_resolve;
endpackage

module top;
  import rnm_pkg::*;
  ravg_net avg_bus;
  thev_net node_bus;
  real d0, d1, d2;
  real v0, r0, v1, r1;

  assign avg_bus = d0;
  assign avg_bus = d1;
  assign avg_bus = d2;

  assign node_bus = '{V: v0, R: r0};
  assign node_bus = '{V: v1, R: r1};

  initial begin
    d0 = 1.0; d1 = 2.0; d2 = 3.0;
    v0 = 3.0; r0 = 100.0;
    v1 = 0.0; r1 = 200.0;
    #5;
    $display("T1 avg=%.3f V=%.3f R=%.2f", avg_bus, node_bus.V, node_bus.R);
    d2 = 9.0;
    v1 = 1.5;
    #5;
    $display("T2 avg=%.3f V=%.3f R=%.2f", avg_bus, node_bus.V, node_bus.R);
    d0 = 4.0;
    r0 = 200.0;
    #5;
    $display("T3 avg=%.3f V=%.3f R=%.2f", avg_bus, node_bus.V, node_bus.R);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "T1 avg=2.000 V=2.000 R=66.67\n"
            "T2 avg=4.000 V=2.500 R=66.67\n"
            "T3 avg=5.000 V=2.250 R=100.00\n");
}

TEST(SvppRnmOopTypesTest, NettypeRnmRuntime4StateNan) {
  const auto res = CompileAndRun(R"sv(
package rnm_edge_pkg;
  function automatic logic [7:0] bit_or_res(input logic [7:0] drivers[]);
    logic [7:0] acc;
    int i;
    acc = 8'h00;
    for (i = 0; i < drivers.size(); i = i + 1) begin
      acc = acc | drivers[i];
    end
    return acc;
  endfunction

  function automatic real real_sum_nan(input real drivers[]);
    real total;
    int i;
    total = 0.0;
    for (i = 0; i < drivers.size(); i = i + 1) begin
      total = total + drivers[i];
    end
    return total;
  endfunction

  nettype logic [7:0] wor8_net with bit_or_res;
  nettype real rsum_nan_net with real_sum_nan;
endpackage

module top;
  import rnm_edge_pkg::*;
  wor8_net bus4s;
  rsum_nan_net rbus;
  logic [7:0] a, b;
  real r1, r2;
  real r_snap;

  assign bus4s = a;
  assign bus4s = b;
  assign rbus = r1;
  assign rbus = r2;

  initial begin
    a = 8'b1010_0x00;
    b = 8'b0101_101z;
    r1 = 1.5;
    r2 = 2.5;
    #5;
    $display("S1 eq=%0d r=%.2f", (bus4s === 8'b1111_1x1x), rbus);

    // Force overrides custom nettype resolution; release restores custom resolution.
    force rbus = 99.0;
    #5;
    $display("FORCED r=%.2f", rbus);
    release rbus;
    #5;
    $display("RELEASED r=%.2f", rbus);

    // NaN propagation through resolution function (`NaN != NaN` is true per IEEE-754).
    r1 = $sqrt(-1.0);
    #5;
    r_snap = rbus;
    $display("NAN is_nan=%0d", (r_snap != r_snap));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "S1 eq=1 r=4.00\n"
            "FORCED r=99.00\n"
            "RELEASED r=4.00\n"
            "NAN is_nan=1\n");
}

TEST(SvppRnmOopTypesTest, NettypeRnmPortAndParameterizedModules) {
  const auto res = CompileAndRun(R"sv(
package net_port_pkg;
  typedef struct {
    real V;
    real R;
  } ee_t;

  function automatic ee_t ee_resolve(input ee_t drivers[]);
    ee_t out;
    real g_sum, iv_sum, g;
    int i;
    g_sum = 0.0;
    iv_sum = 0.0;
    for (i = 0; i < drivers.size(); i = i + 1) begin
      if (drivers[i].R > 0.0) begin
        g = 1.0 / drivers[i].R;
        g_sum = g_sum + g;
        iv_sum = iv_sum + drivers[i].V * g;
      end
    end
    if (g_sum > 0.0) begin
      out.V = iv_sum / g_sum;
      out.R = 1.0 / g_sum;
    end else begin
      out.V = 0.0;
      out.R = 0.0;
    end
    return out;
  endfunction

  nettype ee_t ee_net with ee_resolve;
endpackage

module thev_src #(parameter real RES = 100.0) (
  input real vin,
  inout net_port_pkg::ee_net node
);
  assign node = '{V: vin, R: RES};
endmodule

module thev_probe (
  input net_port_pkg::ee_net node,
  output real v_out,
  output real r_out
);
  assign v_out = node.V;
  assign r_out = node.R;
endmodule

module top;
  import net_port_pkg::*;
  ee_net shared_bus;
  real v_a, v_b;
  real v_obs, r_obs;

  thev_src #(.RES(100.0)) u_drv_a(.vin(v_a), .node(shared_bus));
  thev_src #(.RES(100.0)) u_drv_b(.vin(v_b), .node(shared_bus));
  thev_probe u_probe(.node(shared_bus), .v_out(v_obs), .r_out(r_obs));

  initial begin
    v_a = 4.0;
    v_b = 0.0;
    #5;
    $display("P1 V=%.2f R=%.2f", v_obs, r_obs);
    v_b = 2.0;
    #5;
    $display("P2 V=%.2f R=%.2f", v_obs, r_obs);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "P1 V=2.00 R=50.00\n"
            "P2 V=3.00 R=50.00\n");
}

TEST(SvppRnmOopTypesTest, NettypeRnmInvalidSignatureRejected) {
  // 1. Unresolved resolution function name.
  EXPECT_FALSE(svpp::frontend::CompileString("bad_nettype_missing.sv", R"sv(
package p;
  nettype real rnet with missing_res_fn;
endpackage
module top; import p::*; rnet x; endmodule
)sv")
                   .has_value());

  // 2. Task instead of function.
  EXPECT_FALSE(svpp::frontend::CompileString("bad_nettype_task.sv", R"sv(
package p;
  task automatic bad_task(input real d[]); endtask
  nettype real rnet with bad_task;
endpackage
module top; import p::*; rnet x; endmodule
)sv")
                   .has_value());

  // 3. Void return function.
  EXPECT_FALSE(svpp::frontend::CompileString("bad_nettype_void.sv", R"sv(
package p;
  function automatic void bad_void(input real d[]); endfunction
  nettype real rnet with bad_void;
endpackage
module top; import p::*; rnet x; endmodule
)sv")
                   .has_value());

  // 4. Scalar argument instead of dynamic array.
  EXPECT_FALSE(svpp::frontend::CompileString("bad_nettype_scalar.sv", R"sv(
package p;
  function automatic real bad_scalar(input real d); return d; endfunction
  nettype real rnet with bad_scalar;
endpackage
module top; import p::*; rnet x; endmodule
)sv")
                   .has_value());

  // 5. Wrong argument count (2 arguments).
  EXPECT_FALSE(svpp::frontend::CompileString("bad_nettype_2args.sv", R"sv(
package p;
  function automatic real bad_two(input real d[], input int n); return 0.0; endfunction
  nettype real rnet with bad_two;
endpackage
module top; import p::*; rnet x; endmodule
)sv")
                   .has_value());

  // 6. Mismatched return/element data type (int vs real).
  EXPECT_FALSE(svpp::frontend::CompileString("bad_nettype_mismatch.sv", R"sv(
package p;
  function automatic int bad_int_res(input int d[]); return 0; endfunction
  nettype real rnet with bad_int_res;
endpackage
module top; import p::*; rnet x; endmodule
)sv")
                   .has_value());

  // 7. Procedural assignment to a nettype net is illegal (§6.5).
  EXPECT_FALSE(svpp::frontend::CompileString("bad_nettype_proc_assign.sv", R"sv(
package p;
  function automatic real rsum(input real d[]); return 0.0; endfunction
  nettype real rnet with rsum;
endpackage
module top;
  import p::*;
  rnet x;
  initial x = 1.0;
endmodule
)sv")
                   .has_value());
}

// =============================================================================
// 2. Per-Specialization Static Class Properties (IEEE §8.25)
// =============================================================================

TEST(SvppRnmOopTypesTest, ParamClassStaticSpecCompileSema) {
  const auto res = CompileAndRun(R"sv(
class Counter #(int W = 8);
  static int cnt = 0;
  bit [W-1:0] data;
  function new(bit [W-1:0] d);
    data = d;
    cnt = cnt + 1;
  endfunction
  static function int get_cnt();
    return cnt;
  endfunction
endclass

class Box #(type T = int);
  static int cnt = 0;
  T val;
  function new(T v);
    val = v;
    cnt = cnt + 1;
  endfunction
endclass

module top;
  initial begin
    Counter#(8) c8a, c8b;
    Counter#(16) c16;
    Box#(int) bi1, bi2;
    Box#(byte) bb1;

    c8a = new(8'hAA);
    c8b = new(8'hBB);
    c16 = new(16'h1234);
    $display("W8=%0d,%0d,%0d W16=%0d,%0d,%0d",
             Counter#(8)::cnt, c8a.cnt, Counter#(8)::get_cnt(),
             Counter#(16)::cnt, c16.cnt, Counter#(16)::get_cnt());

    c8a.cnt = 10;
    Counter#(16)::cnt = 77;
    $display("AFTER W8=%0d,%0d W16=%0d,%0d",
             Counter#(8)::cnt, c8b.cnt, Counter#(16)::cnt, c16.cnt);

    bi1 = new(100);
    bi2 = new(200);
    bb1 = new(8'sd7);
    $display("TYPE int=%0d,%0d byte=%0d,%0d",
             Box#(int)::cnt, bi1.cnt, Box#(byte)::cnt, bb1.cnt);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "W8=2,2,2 W16=1,1,1\n"
            "AFTER W8=10,10 W16=77,77\n"
            "TYPE int=2,2 byte=1,1\n");
}

TEST(SvppRnmOopTypesTest, ParamClassStaticSpecRuntime4State) {
  const auto res = CompileAndRun(R"sv(
class RegMask #(int W = 4);
  static logic [W-1:0] mask = '0;
endclass

module top;
  initial begin
    RegMask#(4) r4;
    RegMask#(8) r8;
    r4 = new();
    r8 = new();
    RegMask#(4)::mask = 4'b1x0z;
    RegMask#(8)::mask = 8'b1100_zx10;
    $display("M4=%0d M8=%0d B4=%0d B8=%0d",
             (r4.mask === 4'b1x0z),
             (r8.mask === 8'b1100_zx10),
             $bits(RegMask#(4)::mask),
             $bits(RegMask#(8)::mask));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "M4=1 M8=1 B4=4 B8=8\n");
}

TEST(SvppRnmOopTypesTest, ParamClassStaticSpecPolymorphismGenerics) {
  const auto res = CompileAndRun(R"sv(
class Registry #(int W = 8);
  static int cnt = 0;
  static function void bump(int delta);
    cnt = cnt + delta;
  endfunction
endclass

module worker #(parameter int W = 8, parameter int STEP = 1);
  initial begin
    Registry#(W)::bump(STEP);
  end
endmodule

module top;
  worker #(.W(8), .STEP(3)) u8a();
  worker #(.W(8), .STEP(4)) u8b();
  worker #(.W(16), .STEP(50)) u16();
  initial begin
    #5;
    $display("MODSPEC W8=%0d W16=%0d", Registry#(8)::cnt, Registry#(16)::cnt);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "MODSPEC W8=7 W16=50\n");
}

TEST(SvppRnmOopTypesTest, ParamClassStaticSpecErrorNegSafety) {
  // 1. Bare `C::cnt` outside parameterized class scope resolves to the canonical default
  // specialization when every non-localparam parameter has a default, sharing storage with
  // `C#(8)::cnt`.
  const auto ok_def = CompileAndRun(R"sv(
class C #(int W = 8);
  static int cnt = 0;
endclass
module top;
  initial begin
    C::cnt = 5;
    C#(8)::cnt = C#(8)::cnt + 2;
    $display("DEF_SPEC=%0d:%0d", C::cnt, C#(8)::cnt);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(ok_def.has_value()) << ok_def.error().Format();
  EXPECT_EQ(ok_def->stdout_text, "DEF_SPEC=7:7\n");

  // 2. Bare `NoDef::cnt` is still illegal when any non-localparam parameter lacks a default.
  const auto missing_def = svpp::frontend::CompileString("bare_param_static_nodef.sv", R"sv(
class NoDef #(int W);
  static int cnt = 0;
endclass
module top;
  initial NoDef::cnt = 1;
endmodule
)sv");
  ASSERT_FALSE(missing_def.has_value());
  EXPECT_NE(missing_def.error().message.find("explicit specialization"), std::string::npos)
      << missing_def.error().message;

  // 3. Writing a `static const` property is illegal (§8.19).
  EXPECT_FALSE(svpp::frontend::CompileString("write_static_const.sv", R"sv(
class C #(int W = 8);
  static const int LIMIT = 42;
endclass
module top;
  initial C#(8)::LIMIT = 99;
endmodule
)sv")
                   .has_value());
}

// =============================================================================
// 3. Mutually Recursive Forward `typedef class` (IEEE §8.25 / §6.18)
// =============================================================================

TEST(SvppRnmOopTypesTest, TypedefClassMutualFwdCompileSema) {
  const auto res = CompileAndRun(R"sv(
typedef class PeerB;

class PeerA;
  int id;
  PeerB b;
  function new(int i);
    id = i;
  endfunction
  function int sum_with_b();
    return id + b.code;
  endfunction
endclass

class PeerB;
  int code;
  PeerA a;
  function new(int c);
    code = c;
  endfunction
  function int round_trip();
    return code + a.id + a.b.code;
  endfunction
endclass

module top;
  initial begin
    PeerA a;
    PeerB b;
    a = new(10);
    b = new(25);
    a.b = b;
    b.a = a;
    $display("MUTUAL sum=%0d rt=%0d same=%0d", a.sum_with_b(), b.round_trip(), (a.b.a == a));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "MUTUAL sum=35 rt=60 same=1\n");
}

TEST(SvppRnmOopTypesTest, TypedefClassMutualFwdRuntime4State) {
  const auto res = CompileAndRun(R"sv(
typedef class LinkB;

class LinkA;
  logic [15:0] tag;
  LinkB peer;
  function new(logic [15:0] t);
    tag = t;
  endfunction
endclass

class LinkB;
  logic [15:0] mask;
  LinkA back;
  function new(logic [15:0] m);
    mask = m;
  endfunction
endclass

module top;
  initial begin
    LinkA a1;
    LinkB b1;
    a1 = new(16'hA5xZ);
    b1 = new(16'h0F1x);
    a1.peer = b1;
    b1.back = a1;
    $display("CYCLIC4S a=%0d b=%0d hop=%0d",
             (a1.tag === 16'hA5xZ),
             (a1.peer.mask === 16'h0F1x),
             (b1.back.peer.back.tag === 16'hA5xZ));
    a1.peer.back.tag = 16'h12z4;
    $display("UPDATED=%0d", (a1.tag === 16'h12z4));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "CYCLIC4S a=1 b=1 hop=1\nUPDATED=1\n");
}

TEST(SvppRnmOopTypesTest, TypedefClassMutualFwdPolymorphismGenerics) {
  const auto res = CompileAndRun(R"sv(
typedef class BaseNode;

class GraphOwner;
  BaseNode head;
  function int eval_head();
    return head.score();
  endfunction
endclass

class BaseNode;
  GraphOwner owner;
  virtual function int score();
    return 1;
  endfunction
endclass

class WeightedNode extends BaseNode;
  int w;
  function new(int weight);
    w = weight;
  endfunction
  virtual function int score();
    return w * 10;
  endfunction
endclass

typedef class GenNode;
class GenNode #(type T = int);
  T payload;
  GenNode#(T) next;
  function new(T p);
    payload = p;
  endfunction
endclass

module top;
  initial begin
    GraphOwner g;
    WeightedNode wn;
    GenNode#(int) n1, n2;
    g = new();
    wn = new(7);
    n1 = new(11);
    n2 = new(22);
    g.head = wn;
    wn.owner = g;
    n1.next = n2;
    n2.next = n1;
    $display("POLY score=%0d back=%0d gen=%0d,%0d",
             g.eval_head(), (wn.owner.head == wn), n1.next.payload, n2.next.payload);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "POLY score=70 back=1 gen=22,11\n");
}

TEST(SvppRnmOopTypesTest, TypedefClassMutualFwdNullDerefSafety) {
  // 1. Reading instance field through null handle must raise a runtime error (§8.4).
  {
    const auto res = CompileAndRun(R"sv(
typedef class B;
class A;
  B b;
endclass
class B;
  int val;
endclass
module top;
  initial begin
    A a;
    int x;
    a = new();
    x = a.b.val;
    $display("x=%0d", x);
  end
endmodule
)sv");
    ASSERT_FALSE(res.has_value());
    EXPECT_NE(res.error().message.find("null"), std::string::npos);
  }

  // 2. Calling instance method on null handle must raise a runtime error (§8.4).
  {
    const auto res = CompileAndRun(R"sv(
typedef class B;
class A;
  B b;
endclass
class B;
  function int ping(); return 1; endfunction
endclass
module top;
  initial begin
    A a;
    int r;
    a = new();
    r = a.b.ping();
    $display("r=%0d", r);
  end
endmodule
)sv");
    ASSERT_FALSE(res.has_value());
    EXPECT_NE(res.error().message.find("null"), std::string::npos);
  }

  // 3. Static property & static method access via a null handle IS legal (§8.9).
  {
    const auto res = CompileAndRun(R"sv(
class S;
  static int scnt = 55;
  static function int get_s(); return scnt; endfunction
endclass
module top;
  initial begin
    S h;
    h = null;
    $display("STATIC_NULL=%0d,%0d", h.scnt, h.get_s());
    $finish;
  end
endmodule
)sv");
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text, "STATIC_NULL=55,55\n");
  }
}

// =============================================================================
// 4. super.new, Shallow Copy & $cast (IEEE §8.12 / §8.15 / §8.17 / §6.24.2)
// =============================================================================

TEST(SvppRnmOopTypesTest, SuperNewShallowCastCompileSema) {
  const auto res = CompileAndRun(R"sv(
class Inner;
  int tag;
  function new(int t); tag = t; endfunction
endclass

class Base;
  static int seq = 0;
  int base_v;
  int ctor_order;
  Inner sub;
  function new(int v);
    seq = seq + 1;
    ctor_order = seq;
    base_v = v;
  endfunction
endclass

class Derived extends Base;
  int derived_init = base_v + 100;
  int after_init;
  function new(int a);
    super.new(a * 2);
    after_init = derived_init + 1;
  endfunction
endclass

module top;
  initial begin
    Derived d1, d2, d_alias;
    Base b;
    Derived d_cast;
    int ok;

    d1 = new(5);
    d1.sub = new(77);
    $display("CTOR base=%0d dinit=%0d after=%0d seq=%0d",
             d1.base_v, d1.derived_init, d1.after_init, Base::seq);

    // Handle assignment aliases the same object.
    d_alias = d1;
    d_alias.base_v = 20;
    $display("ALIAS d1=%0d", d1.base_v);

    // Shallow copy creates a new object without invoking constructor, copies scalars by value,
    // and copies nested class handles by reference!
    d2 = new d1;
    d2.base_v = 99;
    d2.sub.tag = 88;
    $display("SHALLOW d1_v=%0d d2_v=%0d d1_sub=%0d d2_sub=%0d same_sub=%0d seq=%0d",
             d1.base_v, d2.base_v, d1.sub.tag, d2.sub.tag, (d1.sub == d2.sub), Base::seq);

    // $cast function and task forms.
    b = d2;
    ok = $cast(d_cast, b);
    $display("CAST_FN ok=%0d v=%0d", ok, d_cast.base_v);
    d_cast = null;
    $cast(d_cast, b);
    $display("CAST_TASK v=%0d", d_cast.base_v);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "CTOR base=10 dinit=110 after=111 seq=1\n"
            "ALIAS d1=20\n"
            "SHALLOW d1_v=20 d2_v=99 d1_sub=88 d2_sub=88 same_sub=1 seq=1\n"
            "CAST_FN ok=1 v=99\n"
            "CAST_TASK v=99\n");
}

TEST(SvppRnmOopTypesTest, SuperNewShallowCastRuntime4State) {
  const auto res = CompileAndRun(R"sv(
class Base4;
  logic [15:0] bval;
  function new(logic [15:0] v);
    bval = v;
  endfunction
endclass

class Child4 extends Base4;
  logic [15:0] cval = bval;
  int arr[2];
  function new(logic [15:0] v);
    super.new(v);
    arr[0] = 10;
    arr[1] = 20;
  endfunction
endclass

module top;
  initial begin
    Child4 c1, c2, c_null;
    Base4 b_null;
    int ok_null;
    c1 = new(16'hF0xZ);
    c2 = new c1;
    b_null = null;
    c2.arr[0] = 999;
    ok_null = $cast(c_null, b_null);
    $display("S4 c1_b=%0d c1_c=%0d c2_c=%0d arr=%0d,%0d null_cast=%0d,%0d",
             (c1.bval === 16'hF0xZ),
             (c1.cval === 16'hF0xZ),
             (c2.cval === 16'hF0xZ),
             c1.arr[0], c2.arr[0],
             ok_null, (c_null == null));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "S4 c1_b=1 c1_c=1 c2_c=1 arr=10,999 null_cast=1,1\n");
}

TEST(SvppRnmOopTypesTest, SuperNewShallowCastPolymorphismGenerics) {
  const auto res = CompileAndRun(R"sv(
interface class IRunnable;
  pure virtual function int run_val();
endclass

class GenBase #(int W = 8);
  logic [W-1:0] payload;
  function new(logic [W-1:0] p);
    payload = p;
  endfunction
  virtual function int kind_id();
    return 1;
  endfunction
endclass

class GenImpl #(int W = 8) extends GenBase#(W) implements IRunnable;
  int extra;
  function new(logic [W-1:0] p, int e);
    super.new(p);
    extra = e;
  endfunction
  virtual function int kind_id();
    return 2;
  endfunction
  virtual function int run_val();
    return int'(payload) + extra;
  endfunction
endclass

module top;
  initial begin
    GenImpl#(8) impl;
    GenBase#(8) base_h;
    IRunnable if_h;
    GenImpl#(8) back_h;
    GenImpl#(8) copy_h;
    int ok1, ok2;
    impl = new(8'd12, 30);
    base_h = impl;

    ok1 = $cast(if_h, base_h);
    ok2 = $cast(back_h, if_h);
    copy_h = new back_h;
    copy_h.extra = 100;
    $display("POLY ok=%0d,%0d run=%0d copy_run=%0d kid=%0d",
             ok1, ok2, if_h.run_val(), copy_h.run_val(), base_h.kind_id());
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "POLY ok=1,1 run=42 copy_run=112 kid=2\n");
}

TEST(SvppRnmOopTypesTest, SuperNewShallowCastErrorNegSafety) {
  // 1. $cast function returns 0 on incompatible downcast and leaves destination unchanged.
  {
    const auto res = CompileAndRun(R"sv(
class Base;
  int id = 1;
endclass
class SibA extends Base;
  int a = 10;
endclass
class SibB extends Base;
  int b = 20;
endclass
module top;
  initial begin
    SibA sa;
    SibB sb;
    Base bh;
    int ok;
    sa = new();
    sb = new();
    bh = sa;
    sb.b = 77;
    ok = $cast(sb, bh);
    $display("BAD_FN ok=%0d sb_b=%0d", ok, sb.b);
    $finish;
  end
endmodule
)sv");
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text, "BAD_FN ok=0 sb_b=77\n");
  }

  // 2. $cast task raises a runtime error on incompatible cast.
  {
    const auto res = CompileAndRun(R"sv(
class Base; endclass
class Derived extends Base; endclass
module top;
  initial begin
    Base b;
    Derived d;
    b = new();
    $cast(d, b);
  end
endmodule
)sv");
    ASSERT_FALSE(res.has_value());
    EXPECT_NE(res.error().message.find("$cast"), std::string::npos);
  }

  // 3. Shallow copy of a null handle raises a runtime error (§8.12).
  {
    const auto res = CompileAndRun(R"sv(
class Item;
  int x = 1;
endclass
module top;
  initial begin
    Item a, b;
    a = null;
    b = new a;
    $display("b=%0d", b.x);
  end
endmodule
)sv");
    ASSERT_FALSE(res.has_value());
    EXPECT_NE(res.error().message.find("null"), std::string::npos);
  }

  // 4. Incompatible typed constructor call rejected at compile time (§8.8).
  EXPECT_FALSE(svpp::frontend::CompileString("bad_typed_ctor.sv", R"sv(
class A; endclass
class B; endclass
module top;
  initial begin
    A a;
    a = B::new();
  end
endmodule
)sv")
                   .has_value());
}

// =============================================================================
// 5. Generate-Scoped Subprograms, Mixin Templates, Static Local Inits,
//    Typedef Scope Fallbacks, and Inherited Embedded Covergroups
// =============================================================================

TEST(SvppRnmOopTypesTest, GenerateScopedModuleSubprogram) {
  const auto res = CompileAndRun(R"sv(
module top;
  int out_mod;
  int out_g[2];
  function automatic int read_local(int delta);
    return 100 + delta;
  endfunction
  generate
    for (genvar g = 0; g < 2; g = g + 1) begin : gen_blk
      localparam int BIAS = 10 + g * 10;
      logic [7:0] local_wire;
      function automatic int read_local(int delta);
        return int'(local_wire) + g + BIAS + delta;
      endfunction
      initial begin
        local_wire = 8'd20 + g;
        #1;
        out_g[g] = read_local(5);
      end
    end
  endgenerate
  initial begin
    out_mod = read_local(5);
    #2;
    $display("GEN_SUB mod=%0d g0=%0d g1=%0d", out_mod, out_g[0], out_g[1]);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "GEN_SUB mod=105 g0=35 g1=47\n");
}

TEST(SvppRnmOopTypesTest, MixinTypeParamTemplateSpecialization) {
  const auto res = CompileAndRun(R"sv(
class RealBase;
  int base_val;
  function new(int v);
    base_val = v;
  endfunction
  virtual function int calc();
    return base_val * 2;
  endfunction
endclass

class Mixin #(type BASE = int) extends BASE;
  int bonus;
  function new(int v, int b);
    super.new(v);
    bonus = b;
  endfunction
  virtual function int calc();
    return super.calc() + bonus + base_val;
  endfunction
endclass

class DefaultMixin #(type BASE = RealBase) extends BASE;
  int extra;
  function new(int v, int e);
    super.new(v);
    extra = e;
  endfunction
  virtual function int calc();
    return super.calc() + extra;
  endfunction
endclass

class ConcreteDefault #(int W = 8);
  bit [W-1:0] data;
  function new(bit [W-1:0] d);
    data = d;
  endfunction
  function int get();
    return int'(data);
  endfunction
endclass

module top;
  initial begin
    Mixin#(RealBase) m;
    DefaultMixin dm;
    ConcreteDefault cd;
    m = new(10, 7);
    dm = new(10, 3);
    cd = new(8'd42);
    $display("MIXIN=%0d DEFMIX=%0d DEFAULT_CLS=%0d", m.calc(), dm.calc(), cd.get());
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "MIXIN=37 DEFMIX=23 DEFAULT_CLS=42\n");
}

TEST(SvppRnmOopTypesTest, StaticLocalInitReferencesPriorStaticLocal) {
  const auto res = CompileAndRun(R"sv(
module top;
  function automatic int compute_seed();
    int q[$];
    q.push_back(17);
    return q[0];
  endfunction

  function automatic int get_vals(int add);
    static int a = compute_seed();
    static int b = a + 5;
    return b + add;
  endfunction

  task automatic check_task(output int out_v);
    static int x = compute_seed() + 3;
    static int y = x * 2;
    out_v = y;
  endtask

  initial begin
    int tv;
    check_task(tv);
    $display("STATIC_LOCAL fn=%0d task=%0d", get_vals(8), tv);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "STATIC_LOCAL fn=30 task=40\n");
}

TEST(SvppRnmOopTypesTest, NonParamClassSpecAndBlockTypedefFallback) {
  const auto res = CompileAndRun(R"sv(
class PlainCls;
  static int tag = 99;
  static function int get_tag();
    return tag;
  endfunction
endclass

class ParamHolder #(int W = 8);
  static int val = W;
  static function int get_val();
    return val;
  endfunction
endclass

module top;
  initial begin
    typedef PlainCls plain_t;
    typedef ParamHolder#(16) holder16_t;
    $display("TD_SCOPE plain=%0d h16=%0d", plain_t::get_tag(), holder16_t::get_val());
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "TD_SCOPE plain=99 h16=16\n");
}

}  // namespace
