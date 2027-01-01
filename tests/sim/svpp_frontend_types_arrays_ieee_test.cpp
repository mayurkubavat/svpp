#include <gtest/gtest.h>

#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif

namespace {

svpp::Result<svpp::sim::RunResult> CompileAndRun(const std::string& src,
                                                 const svpp::frontend::CompileOptions& copts = {},
                                                 svpp::sim::RunOptions ropts = {}) {
  auto design = svpp::frontend::CompileString("frontend_types_arrays_ieee_test.sv", src, copts);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design, std::move(ropts));
#ifdef SVPP_HAS_FC4SC
  std::unique_ptr<svpp::sim::CoverageCollector> cov;
  if (copts.features.enable_coverage) {
    cov = svpp::fc4sc_adapter::CreateFc4scCollector();
    kernel.SetCoverageCollector(cov.get());
  }
#endif
  return kernel.Run();
}

// =============================================================================
// 1. const'(expr), expression-context void'(expr), and parameterized size casts
// =============================================================================

TEST(SvppFrontendTypesArraysIeeeTest, ConstCastPreservesValueWidthSignedAndTypes) {
  const auto res = CompileAndRun(R"sv(
module top;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pkt_t;

  initial begin
    automatic logic signed [7:0] sv = -8'sd5;
    automatic logic [7:0] xs = 8'h5x;
    automatic real r = 2.5;
    automatic string s = "ok";
    automatic pkt_t p = 16'habcd;
    $display("sv=%0d w=%0d x=%0d r=%0.1f s=%s hi=%02h lo=%02h",
             const'(sv), $bits(const'(sv)), (const'(xs) === 8'h5x),
             const'(r), const'(s), const'(p).hi, const'(p).lo);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "sv=-5 w=8 x=1 r=2.5 s=ok hi=ab lo=cd\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, VoidCastInExpressionAndStatementContext) {
  const auto res = CompileAndRun(R"sv(
module top;
  int cnt = 0;
  function automatic int bump(int d);
    cnt += d;
    return cnt;
  endfunction

  initial begin
    automatic int q[$] = '{10, 20, 30};
    int dummy;
    void'(bump(3));
    void'(q.pop_front());
    dummy = (void'(bump(4)) == 0) ? 1 : 2;
    $display("cnt=%0d qsz=%0d q0=%0d dummy=%0d", cnt, q.size(), q[0], dummy);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "cnt=7 qsz=2 q0=20 dummy=2\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, ParameterizedSizeCasts) {
  const auto res = CompileAndRun(R"sv(
package cast_pkg;
  localparam int PW = 5;
endpackage

class CastCfg #(int CW = 6);
  localparam int W = CW;
endclass

module top #(parameter int PARAM_W = 4, parameter int A = 3, parameter int B = 5);
  localparam int LP_W = 6;
  initial begin
    automatic logic [15:0] v = 16'h01ff;
    $display("p=%0h pp=%0h lp=%0h ab=%0h pkg=%0h cls=%0h",
             PARAM_W'(v), (PARAM_W)'(v), LP_W'(v), (A + B)'(v),
             cast_pkg::PW'(v), CastCfg#(6)::W'(v));
    $display("bits=%0d,%0d,%0d,%0d,%0d",
             $bits(PARAM_W'(v)), $bits((PARAM_W)'(v)), $bits((A + B)'(v)),
             $bits(cast_pkg::PW'(v)), $bits(CastCfg#(6)::W'(v)));
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "p=f pp=f lp=3f ab=ff pkg=1f cls=3f\nbits=4,4,8,5,6\n");

  const auto bad = svpp::frontend::CompileString("bad_size_cast.sv", R"sv(
module top #(parameter int Z = 0);
  initial begin
    int x = Z'(5);
  end
endmodule
)sv");
  EXPECT_FALSE(bad.has_value());
}

// =============================================================================
// 2. Packed-struct field selects on arbitrary call returns & hier gen-block calls
// =============================================================================

TEST(SvppFrontendTypesArraysIeeeTest, PackedStructFieldSelectOnCallReturns) {
  const auto res = CompileAndRun(R"sv(
package ret_pkg;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } sub_t;

  typedef struct packed {
    logic [7:0] tag;
    sub_t sub;
  } outer_t;

  function automatic outer_t make_pkg(logic [7:0] t, logic [7:0] h, logic [7:0] l);
    outer_t r;
    r.tag = t;
    r.sub.hi = h;
    r.sub.lo = l;
    return r;
  endfunction
endpackage

class Producer;
  logic [7:0] base;
  function new(logic [7:0] b);
    base = b;
  endfunction

  function ret_pkg::outer_t get_pkt();
    return ret_pkg::make_pkg(base, base + 8'h1, base + 8'h2);
  endfunction

  static function ret_pkg::sub_t make_static(logic [7:0] x);
    ret_pkg::sub_t s;
    s.hi = x;
    s.lo = ~x;
    return s;
  endfunction
endclass

module top;
  import ret_pkg::*;

  function automatic outer_t make_local(logic [7:0] x);
    return make_pkg(x, x + 8'h10, x + 8'h20);
  endfunction

  initial begin
    automatic Producer p = new(8'h30);
    sub_t q[$];
    automatic sub_t item = '{hi: 8'hde, lo: 8'had};
    q.push_back(item);
    $display("loc=%02h,%02h,%01h pkg=%02h,%01h obj=%02h,%01h st=%02h q=%02h",
             make_local(8'h05).tag, make_local(8'h05).sub.hi, make_local(8'h05).sub.lo[3:0],
             ret_pkg::make_pkg(8'h99, 8'h77, 8'h5a).sub.hi,
             ret_pkg::make_pkg(8'h99, 8'h77, 8'h5a).sub.lo[3:0],
             p.get_pkt().sub.hi, p.get_pkt().sub.lo[3:0],
             Producer::make_static(8'h42).hi,
             q.pop_front().hi);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "loc=05,15,5 pkg=77,a obj=31,2 st=42 q=de\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, HierarchicalCallsIntoGenerateBlocks) {
  const auto res = CompileAndRun(R"sv(
typedef struct packed {
  logic [7:0] hi;
  logic [7:0] lo;
} gb_pkt_t;

module child #(parameter bit EN = 1);
  for (genvar g = 0; g < 2; g++) begin : gen_blk
    int acc = g * 10;

    function automatic int helper(int x);
      return x + (g + 1) * 100;
    endfunction

    function automatic gb_pkt_t make_pkt(logic [7:0] v);
      gb_pkt_t p;
      p.hi = v + g[7:0];
      p.lo = v - g[7:0];
      return p;
    endfunction

    task automatic bump(int d);
      acc += d;
    endtask

    task automatic inc_one;
      acc += 1;
    endtask
  end

  if (EN) begin : gen_if
    function automatic int fn(int x);
      return x * 3 + 1;
    endfunction
  end
endmodule

module top;
  child #(1) u();
  initial begin
    automatic int a = u.gen_blk[0].helper(5);
    automatic int b = u.gen_blk[1].helper(5);
    automatic int c = u.gen_if.fn(4);
    automatic logic [7:0] ph = u.gen_blk[1].make_pkt(8'h20).hi;
    u.gen_blk[0].bump(7);
    u.gen_blk[1].inc_one;
    $display("a=%0d b=%0d c=%0d ph=%02h acc0=%0d acc1=%0d",
             a, b, c, ph, u.gen_blk[0].acc, u.gen_blk[1].acc);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "a=105 b=205 c=13 ph=21 acc0=7 acc1=11\n");
}

// =============================================================================
// 3. Packed arrays of packed structs (1D/2D, static/dynamic, nested fields)
// =============================================================================

TEST(SvppFrontendTypesArraysIeeeTest, PackedArraysOfPackedStructsReadWrite) {
  const auto res = CompileAndRun(R"sv(
module top;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } sub_t;

  typedef struct packed {
    logic [3:0] tag;
    sub_t sub;
  } entry_t;

  typedef struct packed {
    entry_t [3:0] items;
    sub_t [1:0][1:0] mat;
  } holder_t;

  entry_t [3:0] arr;
  entry_t [0:3] asc;
  entry_t [1:0][2:0] grid;
  holder_t h;

  initial begin
    arr = '{default: '0};
    asc = '{default: '0};
    grid = '0;
    h = '0;

    for (int i = 0; i < 4; i++) begin
      arr[i].tag = i[3:0];
      arr[i].sub.hi = 8'h10 + i[7:0];
      arr[i].sub.lo = 8'h80 + i[7:0];
      asc[i].tag = 4'h9 - i[3:0];
      asc[i].sub.lo = 8'h40 + i[7:0];
      h.items[i].sub.hi = 8'ha0 + i[7:0];
    end

    grid[1][2].tag = 4'hc;
    grid[1][2].sub.lo = 8'h5e;
    grid[1][2].sub.lo[7:4] = 4'hf;

    for (int r = 0; r < 2; r++) begin
      for (int c = 0; c < 2; c++) begin
        h.mat[r][c].lo = 8'h20 + (r * 2 + c);
      end
    end

    begin
      automatic int idx = 2;
      automatic int rr = 1, cc = 2;
      $display("arr=%01h,%02h,%01h asc=%01h,%02h grid=%01h,%02h,%01h h=%02h,%02h",
               arr[idx].tag, arr[idx].sub.hi, arr[idx].sub.lo[3:0],
               asc[idx].tag, asc[idx].sub.lo,
               grid[rr][cc].tag, grid[rr][cc].sub.lo, grid[rr][cc].sub.lo[7:4],
               h.items[3].sub.hi, h.mat[1][0].lo);
    end
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "arr=2,12,2 asc=7,42 grid=c,fe,f h=a3,22\n");
}

// =============================================================================
// 4. Continuous struct-array assigns & -vcs-compat .* implicit port connections
// =============================================================================

TEST(SvppFrontendTypesArraysIeeeTest, ContinuousStructArrayAssigns) {
  const auto res = CompileAndRun(R"sv(
typedef struct packed {
  logic [7:0] a;
  logic [7:0] b;
} ps_t;

typedef struct {
  int id;
  logic [7:0] val;
} us_t;

interface arr_if;
  ps_t items[2];
endinterface

module top;
  ps_t src_p[3];
  ps_t dst_p[3];
  ps_t src_2d[2][2];
  ps_t dst_2d[2][2];
  us_t src_u[2];
  us_t dst_u[2];
  arr_if bus();
  ps_t dst_if[2];

  assign dst_p = src_p;
  assign dst_2d = src_2d;
  assign dst_u = src_u;
  assign dst_if = bus.items;

  initial begin
    src_p[0] = '{a: 8'h11, b: 8'h22};
    src_p[1] = '{a: 8'h33, b: 8'h44};
    src_p[2] = '{a: 8'h55, b: 8'h66};
    src_2d[1][0] = '{a: 8'h77, b: 8'h88};
    src_u[0] = '{id: 10, val: 8'haa};
    src_u[1] = '{id: 20, val: 8'hbb};
    bus.items[0] = '{a: 8'hc1, b: 8'hc2};
    bus.items[1] = '{a: 8'hd1, b: 8'hd2};
    #1;
    $display("p=%02h,%02h p2d=%02h u=%0d,%02h if=%02h,%02h",
             dst_p[0].a, dst_p[2].b, dst_2d[1][0].b,
             dst_u[1].id, dst_u[1].val, dst_if[0].a, dst_if[1].b);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "p=11,66 p2d=88 u=20,bb if=c1,d2\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, VcsCompatImplicitInoutPortConnections) {
  const std::string src = R"sv(
module sub(inout wire [7:0] p, output logic [7:0] seen);
  assign seen = p;
endmodule

module top;
  localparam logic [7:0] p = 8'h5a;
  logic [7:0] seen;
  sub u(.*);
  initial begin
    #1;
    $display("ok");
  end
endmodule
)sv";

  // Strict IEEE mode rejects binding an `inout` port to a parameter via `.*`.
  svpp::frontend::CompileOptions strict_opts;
  strict_opts.vcs_compat_ops = false;
  const auto strict_res = svpp::frontend::CompileString("strict_inout.sv", src, strict_opts);
  EXPECT_FALSE(strict_res.has_value());

  // `-vcs-compat` mode permits the implicit `.*` `inout` connection to a parent parameter.
  svpp::frontend::CompileOptions compat_opts;
  compat_opts.vcs_compat_ops = true;
  const auto compat_res = CompileAndRun(src, compat_opts);
  ASSERT_TRUE(compat_res.has_value()) << compat_res.error().Format();
  EXPECT_EQ(compat_res->stdout_text, "ok\n");
}

// =============================================================================
// 5. Implicit covergroup `cross` coverpoints (IEEE 1800-2023 §19.6)
// =============================================================================

TEST(SvppFrontendTypesArraysIeeeTest, ImplicitCovergroupCrossCoverpoints) {
  svpp::frontend::CompileOptions copts;
  copts.features.enable_coverage = true;
  const auto res = CompileAndRun(R"sv(
module top;
  bit a, b;

  covergroup cg_implicit;
    cross a, b;
  endgroup

  covergroup cg_args with function sample(bit x, bit y);
    cross x, y;
  endgroup

  initial begin
    automatic cg_implicit ci = new();
    automatic cg_args ca = new();
    a = 0; b = 0; ci.sample();
    $display("c1=%0.0f", ci.get_inst_coverage());
    a = 0; b = 1; ci.sample();
    $display("c2=%0.0f", ci.get_inst_coverage());
    a = 1; b = 0; ci.sample();
    a = 1; b = 1; ci.sample();
    $display("c4=%0.0f", ci.get_inst_coverage());

    ca.sample(0, 0);
    ca.sample(1, 1);
    $display("a2=%0.0f", ca.get_inst_coverage());
  end
endmodule
)sv",
                                 copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "c1=25\nc2=50\nc4=100\na2=50\n");
}

// =============================================================================
// 6. N-D mixed fixed+HVL arrays & 2D `a[i] = new[N]` 4-state propagation
// =============================================================================

TEST(SvppFrontendTypesArraysIeeeTest, MultiDimFixedAndMixedArrays) {
  const auto res = CompileAndRun(R"sv(
module top;
  logic [7:0] mix2[2][];
  logic [7:0] mix3[2][3][];
  int mq3[2][2][$];
  logic big_fixed[1500000];

  initial begin
    int loc_2d[2][3];
    for (int i = 0; i < 2; i++) begin
      for (int j = 0; j < 3; j++) begin
        loc_2d[i][j] = i * 10 + j;
      end
    end

    mix2[0] = new[3];
    mix2[1] = new[2];
    mix2[0][2] = 8'ha5;
    mix2[1][1] = 8'h3c;

    mix3[1][2] = new[4];
    mix3[1][2][3] = 8'h7e;

    mq3[1][0].push_back(42);
    mq3[1][0].push_back(99);

    $display("loc=%0d mix2=%02h,%02h mix3=%02h mq=%0d,%0d big=%0d",
             loc_2d[1][2], mix2[0][2], mix2[1][1], mix3[1][2][3],
             mq3[1][0].size(), mq3[1][0][1], $size(big_fixed));
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "loc=12 mix2=a5,3c mix3=7e mq=2,99 big=1500000\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, Dynamic2dInnerNewPropagatesFourState) {
  const auto res = CompileAndRun(R"sv(
class FourStateHolder;
  logic [7:0] ca[][];
  function void init_and_check(output int ok);
    ca = new[2];
    ca[0] = new[3];
    ok = (ca[0][0] === 8'hxx) ? 1 : 0;
    ca[0][1] = 8'h5x;
    ca[0][2] = 8'hz1;
    ok = ok && (ca[0][1] === 8'h5x) && (ca[0][2] === 8'hz1);
  endfunction
endclass

module top;
  logic [7:0] sig_a[][];
  bit [7:0] sig_b[][];

  initial begin
    logic [7:0] loc_a[][];
    automatic FourStateHolder h = new();
    automatic int cls_ok = 0;

    sig_a = new[2];
    sig_a[0] = new[4];
    sig_a[0][1] = 8'h5x;
    sig_a[0][2] = 8'hz1;

    sig_b = new[2];
    sig_b[0] = new[2];

    loc_a = new[2];
    loc_a[1] = new[3];
    loc_a[1][2] = 8'hx9;

    h.init_and_check(cls_ok);

    $display("sig=%0d,%0d,%0d two=%0d loc=%0d,%0d cls=%0d",
             (sig_a[0][0] === 8'hxx), (sig_a[0][1] === 8'h5x), (sig_a[0][2] === 8'hz1),
             (sig_b[0][0] === 8'h00),
             (loc_a[1][0] === 8'hxx), (loc_a[1][2] === 8'hx9),
             cls_ok);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "sig=1,1,1 two=1 loc=1,1 cls=1\n");
}

// =============================================================================
// 7. Genvar shadowing, $fatal edge cases, $bits(iface.sig), ternary let,
//    typedef struct-array lowering, single-eval const array indexing,
//    and uninstantiated vif foreach dims
// =============================================================================

TEST(SvppFrontendTypesArraysIeeeTest, GenvarShadowingInnerAndOuterSignals) {
  const auto res = CompileAndRun(R"sv(
module top;
  int i = 99;
  int out_outer[3];
  int out_inner[2];

  for (genvar i = 0; i < 3; i++) begin : g_outer
    initial out_outer[i] = i + 10;
    if (i == 1) begin : g_mid
      for (genvar i = 0; i < 2; i++) begin : g_inner
        initial out_inner[i] = i + 100;
      end
    end
  end

  initial begin
    #1;
    $display("sig=%0d outer=%0d,%0d,%0d inner=%0d,%0d",
             i, out_outer[0], out_outer[1], out_outer[2], out_inner[0], out_inner[1]);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "sig=99 outer=10,11,12 inner=100,101\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, FatalEdgeCasesProceduralAndElab) {
  // 0-arg parenless `$fatal;`
  const auto r0 = CompileAndRun("module top; initial $fatal; endmodule");
  ASSERT_TRUE(r0.has_value()) << r0.error().Format();
  EXPECT_EQ(r0->fatal_count, 1u);

  // 0-arg `$fatal();`
  const auto r0p = CompileAndRun("module top; initial $fatal(); endmodule");
  ASSERT_TRUE(r0p.has_value()) << r0p.error().Format();
  EXPECT_EQ(r0p->fatal_count, 1u);

  // 1-arg finish_number `$fatal(0);`
  const auto r1 = CompileAndRun("module top; initial $fatal(0); endmodule");
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  EXPECT_EQ(r1->fatal_count, 1u);
  EXPECT_NE(r1->stdout_text.find("$fatal"), std::string::npos) << r1->stdout_text;

  // Standard finish_number + format string `$fatal(1, "boom=%0d", 42);` (no bogus leading `1`)
  const auto r2 = CompileAndRun(R"sv(
module top;
  initial $fatal(1, "boom=%0d", 42);
endmodule
)sv");
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(r2->fatal_count, 1u);
  EXPECT_EQ(r2->stdout_text.rfind("boom=42", 0), 0u) << r2->stdout_text;

  // Omitted finish_number `$fatal(, "omitted=%0d", 7);`
  const auto r3 = CompileAndRun(R"sv(
module top;
  initial $fatal(, "omitted=%0d", 7);
endmodule
)sv");
  ASSERT_TRUE(r3.has_value()) << r3.error().Format();
  EXPECT_EQ(r3->fatal_count, 1u);
  EXPECT_EQ(r3->stdout_text.rfind("omitted=7", 0), 0u) << r3->stdout_text;

  // Elaboration-time `$fatal` in generate blocks
  const auto elab_ok = CompileAndRun(R"sv(
module top #(parameter bit BAD = 0);
  if (BAD) begin : g_err
    $fatal(1, "should_not_fire");
  end
  initial $display("elab_ok");
endmodule
)sv");
  ASSERT_TRUE(elab_ok.has_value()) << elab_ok.error().Format();
  EXPECT_EQ(elab_ok->stdout_text, "elab_ok\n");

  const auto elab_fail = svpp::frontend::CompileString("elab_fatal.sv", R"sv(
module top #(parameter bit BAD = 1);
  if (BAD) begin : g_err
    $fatal(1, "elab_boom");
  end
endmodule
)sv");
  EXPECT_FALSE(elab_fail.has_value());
}

TEST(SvppFrontendTypesArraysIeeeTest, BitsOnInterfaceAndVirtualInterfaceMembers) {
  const auto res = CompileAndRun(R"sv(
interface live_if #(parameter int W = 12);
  logic [W-1:0] data;
  logic [7:0] arr[4];
endinterface

interface uninst_if #(parameter int DW = 24);
  logic [DW-1:0] sig;
  logic [15:0] vec[3];
endinterface

class UninstUser;
  virtual uninst_if uvif;
  function int get_sig_bits();
    return $bits(uvif.sig);
  endfunction
  function int get_vec_bits();
    return $bits(uvif.vec);
  endfunction
endclass

module top;
  live_if #(12) bus();
  virtual live_if #(12) vif;

  initial begin
    automatic UninstUser u = new();
    vif = bus;
    $display("inst=%0d,%0d vif=%0d,%0d uninst=%0d,%0d",
             $bits(bus.data), $bits(bus.arr),
             $bits(vif.data), $bits(vif.arr),
             u.get_sig_bits(), u.get_vec_bits());
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "inst=12,32 vif=12,32 uninst=24,48\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, TernaryLetExpansion) {
  const auto res = CompileAndRun(R"sv(
module top;
  let mux(a, b, c) = a ? b : c;
  let K = 7;

  initial begin
    automatic int s0 = 0, s1 = 1;
    automatic int r1 = mux(s1, 10, 20);
    automatic int r2 = mux(s0, 10, 20);
    automatic int r3 = 1 + mux(s1, 2, 3);
    automatic int r4 = s1 ? K : 0;
    automatic int r5 = s0 ? K : 9;
    $display("%0d,%0d,%0d,%0d,%0d", r1, r2, r3, r4, r5);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "10,20,3,7,9\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, TypedefStructArrayLowering) {
  const auto res = CompileAndRun(R"sv(
typedef struct packed {
  logic [7:0] a;
  logic [7:0] b;
} pair_t;

typedef pair_t pair_arr_t [4];

class Box;
  pair_arr_t items;
  function void fill();
    for (int i = 0; i < 4; i++) begin
      items[i].a = 8'h20 + i[7:0];
      items[i].b = 8'h30 + i[7:0];
    end
  endfunction
endclass

module sink(input pair_arr_t in_arr, output logic [7:0] sum_a);
  assign sum_a = in_arr[0].a + in_arr[3].a;
endmodule

module top;
  pair_arr_t sig_arr;
  logic [7:0] port_sum;
  sink u(.in_arr(sig_arr), .sum_a(port_sum));

  initial begin
    pair_arr_t loc_arr;
    automatic Box bx = new();
    for (int i = 0; i < 4; i++) begin
      sig_arr[i].a = 8'h01 + i[7:0];
      sig_arr[i].b = 8'h10 + i[7:0];
      loc_arr[i] = '{a: 8'h40 + i[7:0], b: 8'h50 + i[7:0]};
    end
    bx.fill();
    #1;
    $display("sig=%02h port=%02h loc=%02h cls=%02h",
             sig_arr[2].b, port_sum, loc_arr[1].a, bx.items[3].b);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "sig=12 port=05 loc=41 cls=33\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, SingleEvalConstArrayIndexing) {
  const auto res = CompileAndRun(R"sv(
module top;
  localparam int LUT[4] = '{10, 20, 30, 40};
  int calls = 0;

  function automatic int next_idx();
    int r = calls;
    calls++;
    return r;
  endfunction

  initial begin
    automatic int i = 0;
    automatic int a = LUT[i++];
    automatic int b = LUT[i++];
    automatic int c = LUT[next_idx()];
    automatic int d = LUT[next_idx()];
    automatic int e = LUT[next_idx()];
    $display("i=%0d calls=%0d vals=%0d,%0d,%0d,%0d,%0d", i, calls, a, b, c, d, e);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "i=2 calls=3 vals=10,20,10,20,30\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, UninstantiatedVifForeachDims) {
  const auto res = CompileAndRun(R"sv(
interface ghost_if;
  int arr[4];
  int grid[2][3];
endinterface

interface live_arr_if;
  int grid[2][3];
endinterface

class GhostWalker;
  virtual ghost_if vif;
  function int sum_ghost();
    int s = 0;
    if (vif == null) return -1;
    foreach (vif.arr[i]) s += vif.arr[i];
    foreach (vif.grid[r, c]) s += vif.grid[r][c];
    return s;
  endfunction
endclass

class LiveWalker;
  virtual live_arr_if lvif;
  function int sum_live();
    int s = 0;
    foreach (lvif.grid[r, c]) s += lvif.grid[r][c];
    return s;
  endfunction
endclass

module top;
  live_arr_if bus();
  initial begin
    automatic GhostWalker gw = new();
    automatic LiveWalker lw = new();
    lw.lvif = bus;
    for (int r = 0; r < 2; r++) begin
      for (int c = 0; c < 3; c++) begin
        bus.grid[r][c] = (r + 1) * 10 + c;
      end
    end
    $display("ghost=%0d live=%0d", gw.sum_ghost(), lw.sum_live());
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "ghost=-1 live=96\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, ScopedClassCastNotShadowedByOuterTypedef) {
  const auto res = CompileAndRun(R"sv(
package cast_scope_pkg;
  localparam int W = 20;
  typedef logic [11:0] base_t;
endpackage

typedef logic [7:0] W;
typedef logic [3:0] base_t;

class BaseTyped #(parameter int N = 12);
  typedef logic [N-1:0] base_t;
endclass

class DerivedTyped extends BaseTyped #(12);
endclass

class SizedParam #(parameter int W = 16);
endclass

class FixedWidthCls;
  localparam int W = 20;
endclass

module top;
  initial begin
    automatic logic [31:0] src = 32'h1234_5678;
    automatic logic [31:0] v_param = SizedParam#(16)::W'(src);
    automatic logic [31:0] v_fixed = FixedWidthCls::W'(src);
    automatic logic [31:0] v_der = DerivedTyped::base_t'(src);
    automatic logic [31:0] v_pkg_w = cast_scope_pkg::W'(src);
    automatic logic [31:0] v_pkg_t = cast_scope_pkg::base_t'(src);
    automatic logic [31:0] v_outer = W'(src);
    $display("p=%05h f=%05h d=%05h pw=%05h pt=%05h o=%05h",
             v_param, v_fixed, v_der, v_pkg_w, v_pkg_t, v_outer);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "p=05678 f=45678 d=00678 pw=45678 pt=00678 o=00078\n");

  const auto huge = svpp::frontend::CompileString("huge_cast_width.sv", R"sv(
module top;
  localparam int TOO_WIDE = 1 << 25;
  logic [7:0] x;
  initial x = TOO_WIDE'(8'h1);
endmodule
)sv");
  EXPECT_FALSE(huge.has_value());
}

TEST(SvppFrontendTypesArraysIeeeTest, CallReturnStructTypeCacheIsolation) {
  const auto res = CompileAndRun(R"sv(
module top;
  typedef struct packed {
    logic [7:0] hdr;
    logic [7:0] payload;
  } pkt_t;

  function automatic pkt_t make_pkt();
    pkt_t r;
    r.hdr = 8'haa;
    r.payload = 8'h55;
    return r;
  endfunction

  class ShadowCaller;
    typedef struct packed {
      logic [3:0] payload;
      logic [11:0] hdr;
    } pkt_t;

    function automatic logic [7:0] read_mod_hdr();
      return make_pkt().hdr;
    endfunction

    function automatic logic [7:0] read_mod_payload();
      return make_pkt().payload;
    endfunction
  endclass

  initial begin
    automatic ShadowCaller sc = new();
    $display("cls=%02h,%02h mod=%02h,%02h",
             sc.read_mod_hdr(), sc.read_mod_payload(),
             make_pkt().hdr, make_pkt().payload);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "cls=aa,55 mod=aa,55\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, MixedArrayNonZeroAndDescendingInnerFixedDims) {
  const auto res = CompileAndRun(R"sv(
module top;
  logic [7:0] a[2][1:4][];
  logic [7:0] b[2][3:0][];
  logic [7:0] c[1:2][4:2][];

  initial begin
    a[0][1] = new[2];
    a[0][1][0] = 8'h11;
    a[0][1][1] = 8'h12;
    a[1][4] = new[1];
    a[1][4][0] = 8'h44;

    b[0][3] = new[2];
    b[0][3][0] = 8'h31;
    b[0][3][1] = 8'h32;
    b[1][0] = new[1];
    b[1][0][0] = 8'h09;

    c[2][4] = new[1];
    c[2][4][0] = 8'hc4;
    c[1][2] = new[1];
    c[1][2][0] = 8'hc2;

    $display("a=%02h,%02h,oob=%0d b=%02h,%02h,z=%0d c=%02h,%02h,oob=%0d",
             a[0][1][1], a[1][4][0], a[0][0].size(),
             b[0][3][1], b[1][0][0], b[0][0].size(),
             c[2][4][0], c[1][2][0], c[2][1].size());
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "a=12,44,oob=0 b=32,09,z=0 c=c4,c2,oob=0\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, ConstCastOnPackedArrayOfPackedStructs) {
  const auto res = CompileAndRun(R"sv(
module top;
  typedef struct packed {
    logic [7:0] tag;
    logic [7:0] val;
  } entry_t;

  initial begin
    automatic entry_t [3:0] p;
    p[0] = '{tag: 8'h10, val: 8'h01};
    p[1] = '{tag: 8'h20, val: 8'h02};
    p[2] = '{tag: 8'h30, val: 8'h03};
    p[3] = '{tag: 8'h40, val: 8'h04};
    $display("p1=%02h,%02h p3=%02h,%02h",
             const'(p[1]).tag, const'(p[1]).val,
             const'(p[3]).tag, const'(p[3]).val);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "p1=20,02 p3=40,04\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, UnqualifiedClassRealArrayReadAndStructContainerRealWrite) {
  const auto res = CompileAndRun(R"sv(
typedef struct {
  real vals[];
  realtime q[$];
} real_box_t;

class TimingStats;
  realtime times[];
  real weights[2];
  real samples[$];

  function void setup();
    times = new[2];
    times[0] = 4.25;
    times[1] = 7.5;
    weights[0] = 1.25;
    weights[1] = 2.75;
    samples.push_back(3.5);
  endfunction

  function real compute_unqual();
    real diff = times[1] - 1.5;
    real wsum = weights[0] + weights[1];
    real s0 = samples[0] + 0.5;
    return diff + wsum + s0;
  endfunction
endclass

module top;
  initial begin
    automatic TimingStats st = new();
    real_box_t box;
    real total;
    real bsum;
    st.setup();
    total = st.compute_unqual();
    box.vals = new[2];
    box.vals[0] = 3;
    box.vals[1] = 4.75;
    box.q.push_back(0.0);
    box.q[0] = 9.5;
    bsum = box.vals[0] + box.vals[1] + box.q[0];
    $display("cls=%0.2f box=%0.2f,%0.2f,%0.2f", total, box.vals[0], box.vals[1], bsum);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "cls=14.00 box=3.00,4.75,17.25\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, ClockingDrivenInputWirePortCollapseAndTransitiveAlias) {
  const std::string src = R"sv(
interface drv_if(input logic clk, inout wire [7:0] bus);
  clocking cb @(posedge clk);
    default input #1step output #1;
    output bus;
  endclocking
endinterface

module mid_drv(input logic clk, inout wire [7:0] m_bus);
  drv_if u_if(.clk(clk), .bus(m_bus));
endmodule

module dut_sink(input logic clk, input wire [7:0] bus, output logic [7:0] q);
  always_ff @(posedge clk) begin
    q <= bus;
  end
endmodule

module top;
  logic clk = 0;
  always #5 clk = ~clk;
  wire [7:0] bus;
  logic [7:0] q;

  mid_drv  u_mid(.clk(clk), .m_bus(bus));
  dut_sink u_dut(.clk(clk), .bus(bus), .q(q));

  initial begin
    @(u_mid.u_if.cb);
    u_mid.u_if.cb.bus <= 8'ha5;
    @(posedge clk);
    #1;
    $display("bus=%02h q=%02h", bus, q);
    $finish;
  end
endmodule
)sv";

  svpp::frontend::CompileOptions default_opts;
  default_opts.preserve_port_signals = false;
  auto design = svpp::frontend::CompileString("cb_transitive_alias.sv", src, default_opts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  EXPECT_FALSE(design->FindSignalAlias("top.u_dut.bus").has_value())
      << "input wire connected to clocking-driven bus must not collapse";

  svpp::sim::RunOptions ropts;
  ropts.max_time = 100;
  const auto run_default = CompileAndRun(src, default_opts, ropts);
  ASSERT_TRUE(run_default.has_value()) << run_default.error().Format();
  EXPECT_EQ(run_default->stdout_text, "bus=a5 q=a5\n");

  svpp::frontend::CompileOptions preserve_opts;
  preserve_opts.preserve_port_signals = true;
  const auto run_preserved = CompileAndRun(src, preserve_opts, ropts);
  ASSERT_TRUE(run_preserved.has_value()) << run_preserved.error().Format();
  EXPECT_EQ(run_default->stdout_text, run_preserved->stdout_text);
}

TEST(SvppFrontendTypesArraysIeeeTest, InstanceArrayOutputConcatLvalSliceProjection) {
  const auto res = CompileAndRun(R"sv(
module byte_gen(input logic [3:0] sel, output logic [7:0] out);
  assign out = {sel, ~sel};
endmodule

module nib_gen(input logic [3:0] sel, output logic [3:0] out);
  assign out = sel + 4'ha;
endmodule

module top;
  logic [7:0] hi, lo;
  logic [5:0] a;
  logic [9:0] b;
  logic [3:0] p_hi;
  logic [1:0] p_mid, p_lo;

  byte_gen u_pair [1:0] (.sel({4'h3, 4'h5}), .out({hi, lo}));
  nib_gen  u_quad [3:0] (.sel({4'h3, 4'h2, 4'h1, 4'h0}), .out({a, b}));
  nib_gen  u_nest [1:0] (.sel({4'h4, 4'h1}), .out({p_hi, {p_mid, p_lo}}));

  initial begin
    #1;
    $display("pair=%02h,%02h quad=%02h,%03h,%04h nest=%01h,%01h,%01h",
             hi, lo, a, b, {a, b}, p_hi, p_mid, p_lo);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "pair=3c,5a quad=37,0ba,dcba nest=e,2,3\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, PackageClassTypedefShadowingAndBaseResolution) {
  const auto res = CompileAndRun(R"sv(
package td_cls_pkg;
  typedef struct packed {
    logic [7:0] pkg_only;
  } shared_t;

  typedef struct packed {
    logic [7:0] outer_v;
  } pkg_vis_t;

  class Payload;
    int v;
    function new(int x);
      v = x;
    endfunction
  endclass

  class BaseCls;
    typedef struct packed {
      logic [7:0] b_hi;
      logic [7:0] b_lo;
    } base_pkt_t;

    typedef struct {
      Payload p;
      int tag;
    } base_wrap_t;
  endclass

  class DerivedCls extends BaseCls;
    typedef struct packed {
      logic [7:0] c_hi;
      logic [7:0] c_lo;
    } shared_t;

    typedef struct {
      Payload item;
      logic [7:0] id;
    } local_wrap_t;

    shared_t s;
    base_pkt_t bp;
    pkg_vis_t pv;
    local_wrap_t lw;
    base_wrap_t bw;

    function void populate();
      shared_t loc_s = '{c_hi: 8'h12, c_lo: 8'h34};
      base_pkt_t loc_b = '{b_hi: 8'h56, b_lo: 8'h78};
      pkg_vis_t loc_p = '{outer_v: 8'h9a};
      s = loc_s;
      bp = loc_b;
      pv = loc_p;
      lw.item = new(42);
      lw.id = 8'hbc;
      bw.p = new(77);
      bw.tag = 9;
    endfunction

    function int inner_sum();
      return int'(s.c_hi) + int'(s.c_lo) + int'(bp.b_hi) + int'(bp.b_lo) +
             int'(pv.outer_v) + lw.item.v + bw.p.v + bw.tag;
    endfunction
  endclass
endpackage

module top;
  import td_cls_pkg::*;

  initial begin
    automatic DerivedCls d = new();
    automatic shared_t ps = '{pkg_only: 8'hde};
    d.populate();
    $display("pkg=%02h cls=%02h,%02h base=%02h,%02h vis=%02h wrap=%0d,%02h,%0d sum=%0d",
             ps.pkg_only, d.s.c_hi, d.s.c_lo, d.bp.b_hi, d.bp.b_lo,
             d.pv.outer_v, d.lw.item.v, d.lw.id, d.bw.p.v, d.inner_sum());
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "pkg=de cls=12,34 base=56,78 vis=9a wrap=42,bc,77 sum=558\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, PartialSliceInoutClockingPortDoesNotClobberUpperBits) {
  svpp::sim::RunOptions ropts;
  ropts.max_time = 100;
  const auto res = CompileAndRun(R"sv(
interface slice_bus_if(input logic clk, inout wire [3:0] data);
  clocking cb @(posedge clk);
    default input #1step output #1;
    output data;
  endclocking
endinterface

module top;
  logic clk = 0;
  always #5 clk = ~clk;
  wire [7:0] full_bus;
  assign full_bus[7:4] = 4'h5;

  slice_bus_if u_if(.clk(clk), .data(full_bus[3:0]));

  initial begin
    @(u_if.cb);
    u_if.cb.data <= 4'ha;
    #2;
    $display("full=%02h hi=%01h lo=%01h", full_bus, full_bus[7:4], full_bus[3:0]);
    $finish;
  end
endmodule
)sv",
                                 {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "full=5a hi=5 lo=a\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, OutOfRangeBitSelectWriteOnConcatAliasedInoutPortIsNoOp) {
  const auto res = CompileAndRun(R"sv(
module concat_oob_child(inout wire [15:0] p);
endmodule

module top;
  wire [7:0] hi;
  wire [7:0] lo;
  assign hi = 8'h3c;
  assign lo[7:1] = 7'h2a;

  concat_oob_child u_child(.p({hi, lo}));

  assign u_child.p[16] = 1'b1;
  assign u_child.p[-1] = 1'b1;
  assign u_child.p[0] = 1'b1;

  initial begin
    #1;
    $display("hi=%02h lo=%02h", hi, lo);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "hi=3c lo=55\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, SamePackageStructTypedefHopAndModuleGlobalRootNoClassLeak) {
  const auto res = CompileAndRun(R"sv(
package hop_pkg;
  class PkgItem;
    int v;
    function new(int x);
      v = x;
    endfunction
  endclass

  typedef PkgItem T;

  typedef struct {
    T item;
    int tag;
  } pkg_outer_t;

  class ShadowCls;
    typedef logic [63:0] T;

    function int read_pkg_outer(pkg_outer_t po);
      return po.item.v + po.tag;
    endfunction
  endclass
endpackage

module top;
  import hop_pkg::*;

  class ModItem;
    int k;
    function new(int x);
      k = x;
    endfunction
  endclass

  typedef ModItem T;

  typedef struct {
    T h;
    int m;
  } mod_outer_t;

  mod_outer_t g_mod;

  class ModShadow;
    typedef logic [63:0] T;

    function int read_mod_global();
      return g_mod.h.k + g_mod.m;
    endfunction
  endclass

  initial begin
    automatic ShadowCls sc = new();
    automatic ModShadow ms = new();
    pkg_outer_t po;
    po.item = new(30);
    po.tag = 5;
    g_mod.h = new(40);
    g_mod.m = 7;
    $display("pkg=%0d mod=%0d", sc.read_pkg_outer(po), ms.read_mod_global());
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "pkg=35 mod=47\n");
}

}  // namespace
