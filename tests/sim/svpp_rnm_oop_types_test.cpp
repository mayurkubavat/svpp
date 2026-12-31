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

// =============================================================================
// 6. S-3: Unified Formal Struct/Collection Arg Hints & Class Method Named /
//    Omitted Default Arguments
// =============================================================================

TEST(SvppRnmOopTypesTest, ClassMethodNamedAndOmittedDefaultArgs) {
  const auto res = CompileAndRun(R"sv(
class BaseCalc;
  int seed;
  function new(int a = 10, int b = 20);
    seed = a * 100 + b;
  endfunction

  virtual function int calc(int a = 1, int b = 2, int c = 3);
    return a * 100 + b * 10 + c;
  endfunction

  static function int static_calc(int a = 4, int b = 5);
    return a * 10 + b;
  endfunction

  task automatic compute_out(int a = 10, output int out_v, input int b = 20);
    out_v = a * 100 + b;
  endtask

  task automatic bump_inout(int scale = 2, inout int acc, input int delta = 5);
    acc = acc * scale + delta;
  endtask

  task automatic mutate_ref(int idx = 0, ref int arr[2], input int val = 77);
    arr[idx] = val;
  endtask
endclass

class SubCalc extends BaseCalc;
  function new(int a = 10, int b = 20);
    super.new(.b(b), .a(a));
  endfunction

  function int call_super_and_bare();
    int r1, r2, r3;
    r1 = super.calc(.b(5));
    r2 = calc(.c(9), .a(7));
    r3 = calc(, 8);
    return r1 + r2 + r3;
  endfunction
endclass

module top;
  int fixed_arr[2];
  initial begin
    SubCalc s1, s2, s3;
    int r_named, r_omit1, r_omit2, r_mix, r_empty_named, r_zero, r_omit_named;
    int r_stat1, r_stat2, r_sub;
    int out_v, acc_v;

    s1 = new(.b(5));
    s2 = new(, 7);
    s3 = new();

    r_named = s1.calc(.c(9), .a(4));
    r_omit1 = s1.calc(, 5);
    r_omit2 = s1.calc(, , 8);
    r_mix = s1.calc(6, .c(7));
    r_empty_named = s1.calc(.a(), .b(4));
    r_zero = s1.calc();
    r_omit_named = s1.calc(, .b(4));

    r_stat1 = BaseCalc::static_calc(.b(9));
    r_stat2 = BaseCalc::static_calc(, 3);
    r_sub = s1.call_super_and_bare();

    out_v = 0;
    s1.compute_out(.b(6), .out_v(out_v));
    acc_v = 11;
    s1.bump_inout(.delta(3), .acc(acc_v));
    fixed_arr[0] = 1;
    fixed_arr[1] = 2;
    s1.mutate_ref(.idx(1), .arr(fixed_arr));

    $display("CTOR=%0d,%0d,%0d", s1.seed, s2.seed, s3.seed);
    $display("CALC=%0d,%0d,%0d,%0d,%0d,%0d,%0d",
             r_named, r_omit1, r_omit2, r_mix, r_empty_named, r_zero, r_omit_named);
    $display("STAT=%0d,%0d SUB=%0d", r_stat1, r_stat2, r_sub);
    $display("LVAL out=%0d acc=%0d arr=%0d,%0d", out_v, acc_v, fixed_arr[0], fixed_arr[1]);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // s1.seed = 10*100+5=1005, s2.seed = 10*100+7=1007, s3.seed = 10*100+20=1020
  // r_named = 429, r_omit1 = 153, r_omit2 = 128, r_mix = 627, r_empty_named = 143, r_zero = 123
  // r_omit_named = 143
  // r_stat1 = 49, r_stat2 = 43
  // r_sub = 153 + 729 + 183 = 1065
  // out_v = 1006, acc_v = 11*2+3 = 25, fixed_arr = {1, 77}
  EXPECT_EQ(res->stdout_text,
            "CTOR=1005,1007,1020\n"
            "CALC=429,153,128,627,143,123,143\n"
            "STAT=49,43 SUB=1065\n"
            "LVAL out=1006 acc=25 arr=1,77\n");
}

TEST(SvppRnmOopTypesTest, ClassMethodStructAndCollectionPatternArgHints) {
  const auto res = CompileAndRun(R"sv(
package s3_hint_pkg;
  typedef struct {
    int x;
    int arr[2];
  } inner_s;

  typedef struct {
    int a;
    inner_s sub;
  } outer_s;

  typedef struct {
    int k;
    int v;
  } pair_s;

  typedef pair_s pair_q_t[$];
  typedef pair_s pair_arr_t[2];

  class BaseHolder;
    int init_sum;

    function new(outer_s s = '{a: 1, sub: '{x: 2, arr: '{3, 4}}});
      init_sum = s.a + s.sub.x + s.sub.arr[0] + s.sub.arr[1];
    endfunction

    virtual function int take_outer(outer_s s = '{a: 2, sub: '{x: 3, arr: '{4, 5}}},
                                    int bias = 10);
      return s.a + s.sub.x + s.sub.arr[0] + s.sub.arr[1] + bias;
    endfunction

    static function int static_outer(outer_s s);
      return s.a * 10 + s.sub.x + s.sub.arr[0] + s.sub.arr[1];
    endfunction

    function int take_q(pair_s q[$] = '{ '{k: 1, v: 2}, '{k: 3, v: 4} }, int bias = 0);
      int sum;
      sum = bias;
      foreach (q[i]) begin
        sum = sum + q[i].k * 10 + q[i].v;
      end
      return sum;
    endfunction

    function int take_td_q(pair_q_t q);
      int sum;
      sum = 0;
      foreach (q[i]) begin
        sum = sum + q[i].k + q[i].v;
      end
      return sum;
    endfunction

    function int take_arr(pair_arr_t a);
      return a[0].k + a[0].v + a[1].k + a[1].v;
    endfunction

    function int take_dyn(pair_s d[]);
      int sum;
      sum = 0;
      foreach (d[i]) begin
        sum = sum + d[i].k + d[i].v;
      end
      return sum;
    endfunction
  endclass

  class SubHolder extends BaseHolder;
    function new(outer_s s = '{a: 1, sub: '{x: 2, arr: '{3, 4}}});
      super.new(s);
    endfunction

    function int via_super();
      return super.take_outer('{a: 5, sub: '{x: 6, arr: '{7, 8}}}, 0);
    endfunction
  endclass

  class ParamBox #(type T = int, int DEF = 100);
    function int eval_item(T item, int bias = DEF);
      return item.a + item.sub.x + item.sub.arr[0] + item.sub.arr[1] + bias;
    endfunction
  endclass
endpackage

module top;
  initial begin
    s3_hint_pkg::SubHolder h1, h2;
    s3_hint_pkg::ParamBox#(s3_hint_pkg::outer_s, 50) pb;
    int r_outer, r_outer_def, r_super, r_static;
    int r_q, r_q_def, r_td_q, r_arr, r_dyn, r_param;

    h1 = new();
    h2 = new('{a: 10, sub: '{x: 20, arr: '{30, 40}}});
    pb = new();

    r_outer = h1.take_outer('{a: 1, sub: '{x: 2, arr: '{3, 4}}}, 100);
    r_outer_def = h1.take_outer(.bias(20));
    r_super = h1.via_super();
    r_static = s3_hint_pkg::BaseHolder::static_outer('{a: 3, sub: '{x: 4, arr: '{5, 6}}});

    r_q = h1.take_q('{ '{k: 2, v: 5}, '{k: 3, v: 7} });
    r_q_def = h1.take_q(.bias(5));
    r_td_q = h1.take_td_q('{ '{k: 1, v: 2}, '{k: 3, v: 4}, '{k: 5, v: 6} });
    r_arr = h1.take_arr('{ '{k: 4, v: 5}, '{k: 6, v: 7} });
    r_dyn = h1.take_dyn('{ '{k: 8, v: 9}, '{k: 10, v: 11} });
    r_param = pb.eval_item(.item('{a: 1, sub: '{x: 2, arr: '{3, 4}}}));

    $display("INIT=%0d,%0d", h1.init_sum, h2.init_sum);
    $display("OUTER=%0d,%0d,%0d,%0d", r_outer, r_outer_def, r_super, r_static);
    $display("COLL=%0d,%0d,%0d,%0d,%0d PARAM=%0d",
             r_q, r_q_def, r_td_q, r_arr, r_dyn, r_param);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // init_sum: h1=1+2+3+4=10, h2=10+20+30+40=100
  // r_outer=110, r_outer_def=2+3+4+5+20=34, r_super=5+6+7+8=26, r_static=30+4+5+6=45
  // r_q=(25)+(37)=62, r_q_def=12+34+5=51, r_td_q=21, r_arr=22, r_dyn=38, r_param=10+50=60
  EXPECT_EQ(res->stdout_text,
            "INIT=10,100\n"
            "OUTER=110,34,26,45\n"
            "COLL=62,51,21,22,38 PARAM=60\n");
}

TEST(SvppRnmOopTypesTest, VirtualOverridePureVirtualAndExternDefaultArgs) {
  const auto res = CompileAndRun(R"sv(
typedef struct {
  int a;
  int b;
} vpair_t;

virtual class AbsOp;
  pure virtual function int op(int a = 10, int b = 20);
  pure virtual function int sum_pair(vpair_t p = '{a: 3, b: 4});
endclass

class AddOp extends AbsOp;
  virtual function int op(int a, int b);
    return a * 100 + b;
  endfunction
  virtual function int sum_pair(vpair_t p);
    return p.a * 10 + p.b;
  endfunction
  extern function int ext_calc(int a = 7, int b = 8);
endclass

function int AddOp::ext_calc(int a, int b);
  return a * 10 + b;
endfunction

module top;
  initial begin
    AddOp impl;
    AbsOp bh;
    int r1, r2, r3, r4, r5, r6, r7, r8;
    impl = new();
    bh = impl;

    r1 = bh.op(.b(5));
    r2 = bh.op(, 6);
    r3 = bh.sum_pair();
    r4 = bh.sum_pair('{a: 8, b: 9});
    r5 = impl.op(.b(3));
    r6 = impl.op();
    r7 = impl.ext_calc(.b(2));
    r8 = impl.ext_calc();

    $display("VIRT=%0d,%0d,%0d,%0d DER=%0d,%0d EXT=%0d,%0d",
             r1, r2, r3, r4, r5, r6, r7, r8);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // r1=1005, r2=1006, r3=34, r4=89, r5=1003, r6=1020, r7=72, r8=78
  EXPECT_EQ(res->stdout_text, "VIRT=1005,1006,34,89 DER=1003,1020 EXT=72,78\n");
}

TEST(SvppRnmOopTypesTest, ClassMethodNamedArgErrorDiagnostics) {
  // 1. Unknown named argument on class method call.
  EXPECT_FALSE(svpp::frontend::CompileString("unknown_named_arg.sv", std::string(R"sv(
class C;
  function int m(int a = 1, int b = 2);
    return a + b;
  endfunction
endclass
module top;
  initial begin
    C c;
    int r;
    c = new();
    r = c.m(.bogus(3));
  end
endmodule
)sv"))
                   .has_value());

  // 2. Duplicate named argument on class method call.
  EXPECT_FALSE(svpp::frontend::CompileString("dup_named_arg.sv", std::string(R"sv(
class C;
  function int m(int a = 1, int b = 2);
    return a + b;
  endfunction
endclass
module top;
  initial begin
    C c;
    int r;
    c = new();
    r = c.m(.a(1), .a(2));
  end
endmodule
)sv"))
                   .has_value());

  // 3. Positional argument after named argument on class method call (IEEE §13.5.4).
  EXPECT_FALSE(svpp::frontend::CompileString("pos_after_named_arg.sv", std::string(R"sv(
class C;
  function int m(int a = 1, int b = 2);
    return a + b;
  endfunction
endclass
module top;
  initial begin
    C c;
    int r;
    c = new();
    r = c.m(.b(2), 1);
  end
endmodule
)sv"))
                   .has_value());

  // 4. Omitted positional slot followed by duplicate named binding to the same slot (§13.5.4).
  EXPECT_FALSE(svpp::frontend::CompileString("omit_dup_slot0.sv", std::string(R"sv(
class C;
  function int m(int a = 1, int b = 2);
    return a + b;
  endfunction
endclass
module top;
  initial begin
    C c;
    int r;
    c = new();
    r = c.m(, .a(1));
  end
endmodule
)sv"))
                   .has_value());

  EXPECT_FALSE(svpp::frontend::CompileString("omit_dup_slot1.sv", std::string(R"sv(
class C;
  function int m(int a = 1, int b = 2, int c = 3);
    return a + b + c;
  endfunction
endclass
module top;
  initial begin
    C c;
    int r;
    c = new();
    r = c.m(1, , .b(2));
  end
endmodule
)sv"))
                   .has_value());
}

TEST(SvppRnmOopTypesTest, PackageTypedefUnpackedDimShadowedByClassAndModuleParam) {
  const auto res = CompileAndRun(R"sv(
package s3_dim_pkg;
  localparam int N = 2;
  typedef struct {
    int k;
    int v;
  } item_s;
  typedef item_s arr_t[N];
endpackage

class ShadowCallee #(int N = 4);
  function int sum_arr(s3_dim_pkg::arr_t a);
    int s;
    s = 0;
    foreach (a[i]) begin
      s = s + a[i].k * 10 + a[i].v;
    end
    return s;
  endfunction
endclass

module top;
  localparam int N = 5;

  function automatic int mod_sum(s3_dim_pkg::arr_t a);
    int s;
    s = 0;
    foreach (a[i]) begin
      s = s + a[i].k * 10 + a[i].v;
    end
    return s;
  endfunction

  initial begin
    ShadowCallee#(4) sc;
    int r_cls_def, r_cls_keyed, r_mod_def;
    sc = new();
    r_cls_def = sc.sum_arr('{default: '{k: 1, v: 2}});
    r_cls_keyed = sc.sum_arr('{0: '{k: 3, v: 4}, default: '{k: 1, v: 2}});
    r_mod_def = mod_sum('{default: '{k: 1, v: 2}});
    $display("SHADOW_DIM cls_def=%0d cls_keyed=%0d mod_def=%0d",
             r_cls_def, r_cls_keyed, r_mod_def);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // s3_dim_pkg::N == 2 (not ShadowCallee::N == 4 or top::N == 5):
  // r_cls_def = 12 + 12 = 24, r_cls_keyed = 34 + 12 = 46, r_mod_def = 12 + 12 = 24
  EXPECT_EQ(res->stdout_text, "SHADOW_DIM cls_def=24 cls_keyed=46 mod_def=24\n");
}

}  // namespace
