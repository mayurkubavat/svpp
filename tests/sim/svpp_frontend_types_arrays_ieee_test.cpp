#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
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
#ifdef SVPP_HAS_CRAVE
  std::unique_ptr<svpp::sim::ConstraintSolver> solver;
  if (copts.features.enable_crv) {
    solver = svpp::crave_adapter::CreateCraveSolver();
    kernel.SetConstraintSolver(solver.get());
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

TEST(SvppFrontendTypesArraysIeeeTest, AlwaysStarUnpackedArraySensitivity) {
  const auto res = CompileAndRun(R"sv(
module top;
  logic [7:0] mem[4];
  logic [7:0] out;

  always @(*) begin
    out = mem[0] + mem[1];
  end

  initial begin
    mem[0] = 8'd10;
    mem[1] = 8'd20;
    #1;
    $display("t1=%0d", out);
    mem[0] = 8'd45;
    #1;
    $display("t2=%0d", out);
    mem[1] = 8'd5;
    #1;
    $display("t3=%0d", out);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "t1=30\nt2=65\nt3=50\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, MultiDimConstArrayParamRomAndStructTableLookup) {
  const auto res = CompileAndRun(R"sv(
package rom_pkg;
  typedef struct packed {
    logic [7:0] tag;
    logic [7:0] val;
  } entry_t;

  localparam int ROM2D[0:1][0:3] = '{'{10, 20, 30, 40}, '{50, 60, 70, 80}};
  localparam int DESC2D[2:1][3:2] = '{'{101, 102}, '{201, 202}};
  localparam int ROM3D[2][2][2] = '{'{'{1, 2}, '{3, 4}}, '{'{5, 6}, '{7, 8}}};
  localparam entry_t STRUCT_TABLE[2] = '{'{tag: 8'ha1, val: 8'h11}, '{tag: 8'hb2, val: 8'h22}};
endpackage

module top;
  int r_calls = 0;
  int c_calls = 0;

  function automatic int next_row();
    int r = r_calls;
    r_calls++;
    return r;
  endfunction

  function automatic int next_col();
    int c = c_calls;
    c_calls++;
    return c;
  endfunction

  initial begin
    automatic int i = 1;
    automatic int j = 2;
    automatic int k = 1;
    automatic int v0 = rom_pkg::ROM2D[next_row()][next_col()];
    automatic int v1 = rom_pkg::ROM2D[next_row()][next_col()];
    automatic int d0 = rom_pkg::DESC2D[2][2];
    automatic int d1 = rom_pkg::DESC2D[i][j];
    automatic int t3 = rom_pkg::ROM3D[i][0][k];
    automatic int s_idx = 1;
    $display("rc=%0d,%0d v=%0d,%0d desc=%0d,%0d r3=%0d st=%02h,%02h",
             r_calls, c_calls, v0, v1, d0, d1, t3,
             rom_pkg::STRUCT_TABLE[s_idx].tag, rom_pkg::STRUCT_TABLE[0].val);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "rc=2,2 v=10,60 desc=102,202 r3=6 st=b2,11\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, NestedClassScopedStaticHvlIndexing) {
  const auto res = CompileAndRun(R"sv(
class Registry;
  static int m_db[string][string];
  static int m_q[string][$];
endclass

module top;
  initial begin
    Registry::m_db["blk"]["a"] = 17;
    Registry::m_db["blk"]["b"] = 25;
    Registry::m_q["ch"].push_back(100);
    Registry::m_q["ch"].push_back(200);
    Registry::m_q["ch"][1] = 250;
    $display("db=%0d,%0d q=%0d,%0d",
             Registry::m_db["blk"]["a"], Registry::m_db["blk"]["b"],
             Registry::m_q["ch"][0], Registry::m_q["ch"][1]);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "db=17,25 q=100,250\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, NonBindUnmatchedWildcardCompatAndContStructElemAssign) {
  const std::string wildcard_src = R"sv(
module leaf(input logic [7:0] a, input logic [7:0] extra_in, output logic [7:0] y);
  assign y = a + 8'd1;
endmodule

module top;
  logic [7:0] a = 8'd9;
  logic [7:0] y;
  leaf u(.*);
  initial begin
    #1;
    $display("y=%0d", y);
  end
endmodule
)sv";

  svpp::frontend::CompileOptions strict_opts;
  strict_opts.vcs_compat_ops = false;
  const auto strict_res = svpp::frontend::CompileString("strict_star.sv", wildcard_src, strict_opts);
  EXPECT_FALSE(strict_res.has_value());

  svpp::frontend::CompileOptions compat_opts;
  compat_opts.vcs_compat_ops = true;
  const auto compat_res = CompileAndRun(wildcard_src, compat_opts);
  ASSERT_TRUE(compat_res.has_value()) << compat_res.error().Format();
  EXPECT_EQ(compat_res->stdout_text, "y=10\n");

  const auto elem_res = CompileAndRun(R"sv(
module top;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pair_t;
  typedef pair_t pair_arr_t[2];

  pair_t s_arr[2];
  pair_arr_t td_arr;
  logic [7:0] x = 8'h34;

  assign s_arr[0] = '{hi: 8'h12, lo: x};
  assign s_arr[1] = '{8'h56, 8'h78};
  assign td_arr[0] = '{hi: 8'hab, lo: 8'hcd};

  initial begin
    #1;
    $display("s=%02h,%02h,%02h td=%02h,%02h",
             s_arr[0].hi, s_arr[0].lo, s_arr[1].lo, td_arr[0].hi, td_arr[0].lo);
  end
endmodule
)sv");
  ASSERT_TRUE(elem_res.has_value()) << elem_res.error().Format();
  EXPECT_EQ(elem_res->stdout_text, "s=12,34,78 td=ab,cd\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, TypedefStructArrayFunctionReturnLayout) {
  const auto res = CompileAndRun(R"sv(
module top;
  typedef struct {
    logic [7:0] tag;
    int payload[2];
  } pkt_t;
  typedef pkt_t pkt_arr_t[2];

  function automatic pkt_arr_t make_arr(int base);
    pkt_arr_t r;
    r[0].tag = 8'h11;
    r[0].payload[0] = base + 1;
    r[0].payload[1] = base + 2;
    r[1].tag = 8'h22;
    r[1].payload[0] = base + 3;
    r[1].payload[1] = base + 4;
    return r;
  endfunction

  initial begin
    automatic pkt_arr_t got = make_arr(100);
    $display("p0=%02h,%0d,%0d p1=%02h,%0d,%0d",
             got[0].tag, got[0].payload[0], got[0].payload[1],
             got[1].tag, got[1].payload[0], got[1].payload[1]);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "p0=11,101,102 p1=22,103,104\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, LocalAndSignalMixedFixedHvlStringArrays) {
  const auto res = CompileAndRun(R"sv(
module top;
  string sig_s_mat[2][];
  int sig_m[int][3];
  string sig_q_arr[2][$];

  initial begin
    string loc_s_mat[2][];
    int loc_m[int][3];
    string loc_q_arr[2][$];

    sig_s_mat[0] = new[2];
    sig_s_mat[0][1] = "sig_hi";
    sig_m[7][2] = 72;
    sig_q_arr[1].push_back("sq0");
    sig_q_arr[1].push_back("sq1");

    loc_s_mat[1] = new[3];
    loc_s_mat[1][2] = "loc_ok";
    loc_m[9][1] = 91;
    loc_q_arr[0].push_back("lq0");

    $display("sig=%s,%0d,%s loc=%s,%0d,%s",
             sig_s_mat[0][1], sig_m[7][2], sig_q_arr[1][1],
             loc_s_mat[1][2], loc_m[9][1], loc_q_arr[0][0]);
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "sig=sig_hi,72,sq1 loc=loc_ok,91,lq0\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, IndexedArrayMethodsCrvParamCastClassStructArrayAndRef2d) {
#ifndef SVPP_HAS_CRAVE
  GTEST_SKIP() << "Requires CRAVE";
#endif
  svpp::frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  const auto res = CompileAndRun(R"sv(
class ParamWidth #(int CW = 4);
  localparam int W = CW;
endclass

class CrvAndItems;
  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
  } item_t;

  localparam int W = 4;
  rand logic [7:0] x;
  rand logic [7:0] y;
  item_t items[2];

  constraint c_low {
    W'(x) == 4'h5;
    x < 8'h20;
    ParamWidth#(4)::W'(y) == 4'h5;
    y < 8'h20;
  }
endclass

module top;
  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
  } s_t;

  function automatic s_t get_m(int r, int c);
    localparam s_t M[2][2] = '{default: '{a: 8'hAA, b: 8'h55}};
    return M[r][c];
  endfunction

  int mat[2][4];
  int dmat[2][7:4];
  int q_arr[2][$];

  function automatic int read_ref2d(ref int a[2][4], input int r, input int c);
    return a[r][c];
  endfunction

  initial begin
    automatic CrvAndItems h = new();
    automatic int idx_q[$];
    automatic int didx_q[$];
    automatic int found_q[$];
    automatic int ok = 0;

    mat = '{'{1, 3, 5, 3}, '{2, 4, 6, 8}};
    dmat[0][7] = 10;
    dmat[0][6] = 99;
    dmat[0][5] = 20;
    dmat[0][4] = 30;
    q_arr[1].push_back(10);
    q_arr[1].push_back(3);
    q_arr[1].push_back(7);

    idx_q = mat[0].find_first_index(x) with (x == 3);
    didx_q = dmat[0].find_first_index(x) with (x == 99);
    found_q = q_arr[1].find(x) with (x > 5);

    h.items[0] = '{a: 8'h41, b: 8'h42};
    h.items[1] = '{a: 8'h51, b: 8'h52};
    ok = h.randomize();

    $display("idx=%0d didx=%0d sum=%0d fsz=%0d f0=%0d crv=%0d,%01h,%01h item=%02h,%02h ref=%0d m=%02h,%02h",
             idx_q[0], didx_q[0], mat[1].sum(), found_q.size(), found_q[0],
             ok, h.x[3:0], h.y[3:0], h.items[1].a, h.items[1].b, read_ref2d(mat, 1, 2),
             get_m(1, 0).a, get_m(1, 0).b);
  end
endmodule
)sv", copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "idx=1 didx=6 sum=20 fsz=2 f0=10 crv=1,5,5 item=51,52 ref=6 m=aa,55\n");

  // IEEE §8.18 ACL enforcement on `local static` nested HVL containers (read & write).
  const auto bad_read = svpp::frontend::CompileString("acl_static_read.sv", R"sv(
class Vault;
  local static int m_secret[2][2];
endclass
module top;
  initial $display("%0d", Vault::m_secret[0][0]);
endmodule
)sv");
  EXPECT_FALSE(bad_read.has_value());

  const auto bad_write = svpp::frontend::CompileString("acl_static_write.sv", R"sv(
class Vault;
  local static int m_secret[2][2];
endclass
module top;
  initial Vault::m_secret[0][0] = 7;
endmodule
)sv");
  EXPECT_FALSE(bad_write.has_value());
}

TEST(SvppFrontendTypesArraysIeeeTest, StructHandleOffsetsExclude64BitUnsignedIntegralsAndGcSafe) {
  const std::string kSv = R"sv(
module top;
  typedef bit [63:0] u64_t;
  typedef struct {
    bit [63:0] raw_u64;
    longint unsigned raw_lu64;
    u64_t td_u64;
    string tag;
    int q[$];
  } rec_t;

  rec_t s1, s2;

  initial begin
    s1.raw_u64 = 64'h0000_0000_0000_0001;
    s1.raw_lu64 = 64'hDEAD_BEEF_CAFE_0002;
    s1.td_u64 = 64'h0000_0000_0000_0003;
    s1.tag = "alpha";
    s1.q.push_back(11);
    s1.q.push_back(22);
    for (int i = 0; i < 16; ++i) begin
      automatic string tmp = $sformatf("tmp_%0d", i);
      if (i == 15 && tmp.len() == 0) $display("unreachable");
    end
    s2 = s1;
    s2.q.push_back(33);
    s2.tag = "beta";
    $display("s1=%016h,%016h,%016h,%s,%0d,%0d s2=%016h,%016h,%016h,%s,%0d,%0d",
             s1.raw_u64, s1.raw_lu64, s1.td_u64, s1.tag, s1.q.size(), s1.q[1],
             s2.raw_u64, s2.raw_lu64, s2.td_u64, s2.tag, s2.q.size(), s2.q[2]);
  end
endmodule
)sv";

  auto design = svpp::frontend::CompileString("struct_gc_u64_offsets.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const svpp::ir::SimSignal* s1_sig = nullptr;
  for (const svpp::ir::SimSignal& sig : design->signals) {
    if (sig.name == "s1") {
      s1_sig = &sig;
      break;
    }
  }
  ASSERT_NE(s1_sig, nullptr);

  uint32_t tag_off = 0u, q_off = 0u, u64_off = 0u, lu64_off = 0u, td_off = 0u;
  int found_fields = 0;
  for (const svpp::ir::StructFieldInfo& sf : s1_sig->StructFields()) {
    if (sf.name == "tag") tag_off = sf.lsb_offset, ++found_fields;
    else if (sf.name == "q") q_off = sf.lsb_offset, ++found_fields;
    else if (sf.name == "raw_u64") u64_off = sf.lsb_offset, ++found_fields;
    else if (sf.name == "raw_lu64") lu64_off = sf.lsb_offset, ++found_fields;
    else if (sf.name == "td_u64") td_off = sf.lsb_offset, ++found_fields;
  }
  ASSERT_EQ(found_fields, 5);

  const auto& offs = s1_sig->embedded_handle_offsets;
  EXPECT_EQ(offs.size(), 2u);
  EXPECT_NE(std::ranges::find(offs, tag_off), offs.end());
  EXPECT_NE(std::ranges::find(offs, q_off), offs.end());
  EXPECT_EQ(std::ranges::find(offs, u64_off), offs.end());
  EXPECT_EQ(std::ranges::find(offs, lu64_off), offs.end());
  EXPECT_EQ(std::ranges::find(offs, td_off), offs.end());
  ASSERT_EQ(s1_sig->embedded_handle_kinds.size(), 2u);
  for (size_t i = 0u; i < offs.size(); ++i) {
    if (offs[i] == tag_off) EXPECT_EQ(s1_sig->embedded_handle_kinds[i], svpp::ir::HvlKind::kString);
    if (offs[i] == q_off) EXPECT_EQ(s1_sig->embedded_handle_kinds[i], svpp::ir::HvlKind::kQueue);
  }

  svpp::sim::RunOptions ropts;
  ropts.hvl_gc_threshold = 2u;
  svpp::sim::Kernel kernel(*design, ropts);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  (void)kernel.CollectGarbage();
  EXPECT_EQ(res->stdout_text,
            "s1=0000000000000001,deadbeefcafe0002,0000000000000003,alpha,2,22 "
            "s2=0000000000000001,deadbeefcafe0002,0000000000000003,beta,3,33\n");

  // Also cover dynamic arrays of anonymous structs, block-local typedef structs, and nested
  // struct dynamic-array fields containing `longint unsigned`, `enum longint unsigned`, and
  // `chandle` via both `new[1]` and `'{ '{...} }` literals.
  const std::string kDynSv = R"sv(
module top;
  typedef enum longint unsigned { E_ZERO = 64'd0, E_ONE = 64'd1 } e64_t;
  typedef struct {
    longint unsigned lu;
    e64_t ev;
    chandle ch;
  } plain_u64_t;
  typedef struct {
    plain_u64_t inner_da[];
  } outer_t;

  struct {
    longint unsigned lu;
    e64_t ev;
    chandle ch;
  } anon_da[];

  outer_t outer_s;

  initial begin
    typedef struct {
      longint unsigned lu;
      e64_t ev;
      chandle ch;
    } blk_u64_t;
    automatic blk_u64_t blk_da[];

    anon_da = new[1];
    anon_da = '{'{64'h0000_0000_0000_0001, E_ONE, null}};

    blk_da = new[1];
    blk_da = '{'{64'h0000_0000_0000_0002, E_ONE, null}};

    outer_s.inner_da = new[1];
    outer_s.inner_da = '{'{64'h0000_0000_0000_0003, E_ZERO, null}};
    begin
      automatic plain_u64_t tmp_inner = outer_s.inner_da[0];
      $display("da=%016h,%0d,%016h,%0d,%016h,%0d",
               anon_da[0].lu, anon_da[0].ev,
               blk_da[0].lu, blk_da[0].ev,
               tmp_inner.lu, tmp_inner.ev);
    end
  end
endmodule
)sv";

  auto dyn_design = svpp::frontend::CompileString("struct_dyn_array_non_handles.sv", kDynSv);
  ASSERT_TRUE(dyn_design.has_value()) << dyn_design.error().Format();

  bool saw_anon_sig = false;
  for (const svpp::ir::SimSignal& sig : dyn_design->signals) {
    if (sig.name == "anon_da") {
      saw_anon_sig = true;
      EXPECT_TRUE(sig.embedded_handle_offsets.empty());
    }
  }
  EXPECT_TRUE(saw_anon_sig);

  int new_count = 0;
  int coll_count = 0;
  auto check_expr = [&](auto&& self, const svpp::ir::IrExpr* ex) -> void {
    if (ex == nullptr) return;
    if (const auto* hn = svpp::ir::GetBoxedIf<svpp::ir::HvlNewIrExpr>(ex->node)) {
      ++new_count;
      EXPECT_TRUE(hn->elem_handle_offsets.empty());
    } else if (const auto* cl = svpp::ir::GetBoxedIf<svpp::ir::CollectionLitIrExpr>(ex->node)) {
      ++coll_count;
      EXPECT_TRUE(cl->elem_handle_offsets.empty());
      for (const auto& e : cl->elems) self(self, e.get());
    }
  };
  auto check_stmt = [&](auto&& self, const svpp::ir::IrStmt* st) -> void {
    if (st == nullptr) return;
    if (const auto* blk = std::get_if<svpp::ir::BlockIrStmt>(&st->node)) {
      for (const auto& s : blk->stmts) self(self, s.get());
    } else if (const auto* as = std::get_if<svpp::ir::AssignIrStmt>(&st->node)) {
      check_expr(check_expr, as->rhs.get());
    }
  };
  for (const svpp::ir::SimProcess& p : dyn_design->processes) {
    for (const svpp::ir::LocalSlotMeta& lm : dyn_design->ProcessLocals(p)) {
      if (lm.name == "blk_da") {
        EXPECT_TRUE(lm.embedded_handle_offsets.empty());
      }
    }
    check_stmt(check_stmt, dyn_design->ProcessBody(p));
  }
  EXPECT_GE(new_count, 3);
  EXPECT_GE(coll_count, 3);

  svpp::sim::Kernel dyn_kernel(*dyn_design, ropts);
  const auto dyn_res = dyn_kernel.Run();
  ASSERT_TRUE(dyn_res.has_value()) << dyn_res.error().Format();
  (void)dyn_kernel.CollectGarbage();
  EXPECT_EQ(dyn_res->stdout_text,
            "da=0000000000000001,1,0000000000000002,1,0000000000000003,0\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, ClockingVifUnpackedArrayPackedSubSelectReadAndDrive) {
  svpp::sim::RunOptions ropts;
  ropts.max_time = 200;
  const auto res = CompileAndRun(R"sv(
interface packed_arr_if(input logic clk);
  logic [1:0][7:0] arr[2];
  logic [7:4] narrow_arr[2];
  clocking cb @(posedge clk);
    default input #1step output #0;
    inout arr;
    inout narrow_arr;
  endclocking
endinterface

module top;
  logic clk = 0;
  always #5 clk = ~clk;

  packed_arr_if u_if(clk);
  virtual packed_arr_if vif;

  initial begin
    vif = u_if;
    u_if.arr[0] = 16'h1234;
    u_if.arr[1] = 16'hABCD;
    u_if.narrow_arr[0] = 4'b1010;
    u_if.narrow_arr[1] = 4'b0101;

    @(vif.cb);
    $display("R1=%02h,%02h,%0b,%0b,%03b H1=%02h,%0b,%03b W=%0d,%0d",
             vif.cb.arr[1][1], vif.cb.arr[1][0],
             vif.cb.narrow_arr[0][6], vif.cb.narrow_arr[1][6],
             vif.cb.narrow_arr[0][7:5],
             u_if.cb.arr[0][1], u_if.cb.narrow_arr[0][7],
             u_if.cb.narrow_arr[0][7:5],
             $bits(vif.cb.arr[1][1]), $bits(vif.cb.narrow_arr[0][6]));

    vif.cb.arr[1][1] <= 8'h5E;
    vif.cb.narrow_arr[0][6] <= 1'b1;
    #1;
    $display("D1=%04h,%04b", u_if.arr[1], u_if.narrow_arr[0]);

    @(vif.cb);
    $display("R2=%02h,%0b", vif.cb.arr[1][1], vif.cb.narrow_arr[0][6]);
    vif.cb.arr[1][1][0] <= 1'b1;
    u_if.cb.arr[0][1] <= 8'h96;
    u_if.cb.narrow_arr[1][7] <= 1'b1;
    #1;
    $display("D2=%04h,%04h,%04b", u_if.arr[1], u_if.arr[0], u_if.narrow_arr[1]);
    $finish;
  end
endmodule
)sv", {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "R1=ab,cd,0,1,101 H1=12,1,101 W=8,1\n"
            "D1=5ecd,1110\n"
            "R2=5e,1\n"
            "D2=5fcd,9634,1101\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, SubprogramTemplatePurityRejectsFixedUnpackedArrayArgs) {
  const std::string kSv = R"sv(
package tmpl_arr_pkg;
  function automatic int add1(input int x);
    return x + 1;
  endfunction

  function automatic int sum2(input int a[2]);
    return a[0] + a[1];
  endfunction

  import "DPI-C" function int dpi_fixed_sum(input int a[2]);
endpackage

module leaf_scalar(input int x, output int y);
  always_comb y = tmpl_arr_pkg::add1(x);
endmodule

module leaf_fixed_arr(input int x, output int y);
  int arr_buf[2];
  always_comb begin
    arr_buf[0] = x;
    arr_buf[1] = x + 2;
    y = tmpl_arr_pkg::sum2(arr_buf);
  end
endmodule

module leaf_dpi_fixed(input int x, output int y);
  int arr_buf[2];
  always_comb begin
    arr_buf[0] = x;
    arr_buf[1] = x + 3;
    y = tmpl_arr_pkg::dpi_fixed_sum(arr_buf);
  end
endmodule

module top;
  int x0 = 5, x1 = 10;
  int ys0, ys1, ya0, ya1, yd0, yd1;
  leaf_scalar u_s0(x0, ys0);
  leaf_scalar u_s1(x1, ys1);
  leaf_fixed_arr u_a0(x0, ya0);
  leaf_fixed_arr u_a1(x1, ya1);
  leaf_dpi_fixed u_d0(x0, yd0);
  leaf_dpi_fixed u_d1(x1, yd1);
endmodule
)sv";

  auto design = svpp::frontend::CompileString("tmpl_pure_dpi_fixed.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  bool saw_sum2_dims = false;
  bool saw_dpi_dims = false;
  for (const svpp::ir::SimSubprogram& sub : design->subprograms) {
    if (sub.full_path.ends_with("sum2") && !sub.args.empty()) {
      saw_sum2_dims = !sub.args[0].dpi_fixed_dims.empty();
    } else if (sub.full_path.ends_with("dpi_fixed_sum") && !sub.args.empty()) {
      saw_dpi_dims = !sub.args[0].dpi_fixed_dims.empty();
    }
  }
  EXPECT_TRUE(saw_sum2_dims);
  EXPECT_TRUE(saw_dpi_dims);

  std::vector<svpp::ir::TemplateId> scalar_tmpls;
  int fixed_arr_procs = 0;
  int dpi_fixed_procs = 0;
  for (const svpp::ir::SimProcess& proc : design->processes) {
    if (!proc.scope.IsValid() || proc.scope.Index() >= design->scopes.size()) continue;
    const std::string& sp = design->scopes[proc.scope.Index()].full_path;
    if (sp == "top.u_s0" || sp == "top.u_s1") {
      scalar_tmpls.push_back(proc.template_id);
    } else if (sp == "top.u_a0" || sp == "top.u_a1") {
      ++fixed_arr_procs;
      EXPECT_FALSE(proc.template_id.IsValid()) << sp;
    } else if (sp == "top.u_d0" || sp == "top.u_d1") {
      ++dpi_fixed_procs;
      EXPECT_FALSE(proc.template_id.IsValid()) << sp;
    }
  }
  ASSERT_EQ(scalar_tmpls.size(), 2u);
  EXPECT_TRUE(scalar_tmpls[0].IsValid());
  EXPECT_EQ(scalar_tmpls[0], scalar_tmpls[1]);
  EXPECT_EQ(fixed_arr_procs, 2);
  EXPECT_EQ(dpi_fixed_procs, 2);
}

TEST(SvppFrontendTypesArraysIeeeTest, ClockingDrivenInputWireBidirectionalCollapse) {
  auto res = CompileAndRun(R"sv(
module cb_leaf(input wire clk, input wire [7:0] bus, input wire [7:0] bi);
  clocking cb @(posedge clk);
    output #0 bus;
    inout  #0 bi;
  endclocking
  initial begin
    @(cb);
    cb.bus <= 8'hA5;
    cb.bi  <= 8'h3C;
    @(cb);
    $display("LEAF bi=%02h", cb.bi);
  end
endmodule

module cb_mid(input wire clk, input wire [7:0] bus, input wire [7:0] bi);
  cb_leaf u_leaf(.clk(clk), .bus(bus), .bi(bi));
endmodule

module top;
  logic clk = 0;
  wire [7:0] net_bus;
  wire [7:0] net_bi;
  always #5 clk = ~clk;
  cb_mid u_mid(.clk(clk), .bus(net_bus), .bi(net_bi));
  initial begin
    #12;
    $display("TOP bus=%02h bi=%02h", net_bus, net_bi);
    #10;
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "TOP bus=a5 bi=3c\n"
            "LEAF bi=3c\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, IndexedNewEventDynamicArrayDistinctHandles) {
  auto res = CompileAndRun(R"sv(
module top;
  event ev_fixed_dyn[2][];
  event ev_2d[][];
  int hit0 = 0, hit1 = 0, hit2 = 0, hit_a = 0, hit_b = 0;
  initial begin
    ev_fixed_dyn[0] = new[3];
    ev_2d = new[2];
    ev_2d[1] = new[2];
    fork
      begin @(ev_fixed_dyn[0][0]); hit0 = 1; end
      begin @(ev_fixed_dyn[0][1]); hit1 = 1; end
      begin @(ev_fixed_dyn[0][2]); hit2 = 1; end
      begin @(ev_2d[1][0]); hit_a = 1; end
      begin @(ev_2d[1][1]); hit_b = 1; end
    join_none
    #1;
    -> ev_fixed_dyn[0][1];
    -> ev_2d[1][0];
    #1;
    $display("H=%0d,%0d,%0d,%0d,%0d", hit0, hit1, hit2, hit_a, hit_b);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "H=0,1,0,1,0\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, InferAstExprWidthNonStructMemberExpr) {
  auto res = CompileAndRun(R"sv(
interface w_if;
  logic clk = 0;
  logic [15:0] bus16;
  wire [3:0] hi4;
  wire [7:0] lo8;
  clocking cb @(posedge clk);
    input bus16;
  endclocking
endinterface

module sub_w;
  logic [23:0] reg24;
endmodule

module concat_io(inout wire [11:0] p);
  assign p = 12'hABC;
endmodule

class cw_cls;
  logic [11:0] f12;
  static logic [19:0] sf20;
endclass

module top;
  w_if u_if();
  sub_w u_sub();
  concat_io u_io(.p({u_if.hi4, u_if.lo8}));
  virtual w_if vif;
  cw_cls obj;
  initial begin
    vif = u_if;
    obj = new();
    #1;
    $display("W=%0d,%0d,%0d,%0d,%0d,%0d IO=%01h,%02h",
             $bits(obj.f12), $bits(obj.sf20), $bits(u_if.bus16),
             $bits(vif.bus16), $bits(u_if.cb.bus16), $bits(u_sub.reg24),
             u_if.hi4, u_if.lo8);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "W=12,20,16,16,16,24 IO=a,bc\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, StructFieldQueuePushInsertAssignPatternHint) {
  auto res = CompileAndRun(R"sv(
module top;
  typedef struct {
    logic [7:0] tag;
    int payload;
  } entry_t;
  typedef struct {
    entry_t q[$];
    int pairs[$][2];
  } holder_t;

  class box_c;
    holder_t h;
  endclass

  holder_t s;
  box_c b;
  initial begin
    s.q.push_back('{tag: 8'h12, payload: 100});
    s.q.push_front('{8'h34, 200});
    s.q.insert(1, '{tag: 8'h56, payload: 300});
    s.pairs.push_back('{11, 22});
    b = new();
    b.h.q.push_back('{tag: 8'h78, payload: 400});
    $display("S=%02h:%0d,%02h:%0d,%02h:%0d P=%0d,%0d B=%02h:%0d",
             s.q[0].tag, s.q[0].payload,
             s.q[1].tag, s.q[1].payload,
             s.q[2].tag, s.q[2].payload,
             s.pairs[0][0], s.pairs[0][1],
             b.h.q[0].tag, b.h.q[0].payload);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "S=34:200,56:300,12:100 P=11,22 B=78:400\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, InterfaceMemberFixedArrayRefAndDynIfArrayIndexing) {
  auto res = CompileAndRun(R"sv(
interface arr_bus_if;
  logic [7:0] mem [0:3];
  int mat [2][3];
endinterface

module top;
  arr_bus_if ifs [2]();
  virtual arr_bus_if vif;

  task automatic inc_all(ref logic [7:0] a [0:3]);
    for (int i = 0; i < 4; i++) a[i] = a[i] + 8'd1;
  endtask

  initial begin
    for (int k = 0; k < 2; k++) begin
      for (int i = 0; i < 4; i++) ifs[k].mem[i] = 8'(k * 16 + i);
      ifs[k].mat[1][2] = (k + 1) * 100;
    end
    vif = ifs[1];
    vif.mem[2]++;
    vif.mat[0][1] = 77;
    inc_all(ifs[0].mem);
    $display("IF0=%0d,%0d,%0d IF1=%0d,%0d,%0d BIT=%0b",
             ifs[0].mem[0], ifs[0].mem[3], ifs[0].mat[1][2],
             ifs[1].mem[2], ifs[1].mat[0][1], vif.mat[1][2],
             vif.mem[2][0]);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "IF0=1,4,100 IF1=19,77,200 BIT=1\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, WholeArrayStructFieldCopyBidirectional) {
  auto res = CompileAndRun(R"sv(
module top;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pkt_t;
  typedef struct {
    int a[0:3];
    pkt_t p[2];
    int m[2][3];
  } bundle_t;

  bundle_t s1, s2;
  int mod_a[0:3];
  int mod_a2[0:3];
  pkt_t mod_p[2];
  pkt_t mod_p2[2];
  int mod_m[2][3];
  int mod_m2[2][3];

  initial begin
    automatic int loc_a[0:3] = '{10, 20, 30, 40};
    automatic int loc_out[0:3];
    mod_a = '{1, 2, 3, 4};
    mod_p = '{'{8'hAA, 8'h11}, '{8'hBB, 8'h22}};
    mod_m = '{'{11, 12, 13}, '{21, 22, 23}};

    s1.a = mod_a;
    s1.p = mod_p;
    s1.m = mod_m;
    s2.a = s1.a;
    mod_a2 = s2.a;
    mod_p2 = s1.p;
    mod_m2 = s1.m;

    s2.a = loc_a;
    loc_out = s2.a;

    $display("A=%0d,%0d P=%02h%02h,%02h%02h M=%0d,%0d L=%0d,%0d",
             mod_a2[0], mod_a2[3],
             mod_p2[0].hi, mod_p2[0].lo, mod_p2[1].hi, mod_p2[1].lo,
             mod_m2[0][2], mod_m2[1][1],
             loc_out[0], loc_out[3]);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "A=1,4 P=aa11,bb22 M=13,22 L=10,40\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, ConstUnpackedArrayOfStructParamStringRealAccess) {
  auto res = CompileAndRun(R"sv(
module top;
  typedef struct {
    string name;
    real gain;
    int addr;
  } cfg_t;

  localparam cfg_t CFG[0:2] = '{
    '{"alpha", 1.5,  100},
    '{"beta",  2.25, 200},
    '{"gamma", 3.5,  300}
  };
  localparam string S1 = CFG[1].name;
  localparam real G2 = CFG[2].gain;
  localparam int A0 = CFG[0].addr;

  initial begin
    $display("C=%s:%.2f:%0d", S1, G2, A0);
    for (int i = 0; i < 3; i++) begin
      $display("D%0d=%s:%.2f:%0d", i, CFG[i].name, CFG[i].gain, CFG[i].addr);
    end
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "C=beta:3.50:100\n"
            "D0=alpha:1.50:100\n"
            "D1=beta:2.25:200\n"
            "D2=gamma:3.50:300\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, NdStaticConstArrayElemEvalBounds) {
  auto res = CompileAndRun(R"sv(
module top;
  localparam int TBL2 [1:2][3:5] = '{ '{11, 12, 13}, '{21, 22, 23} };
  localparam int DESC2 [2:1][4:2] = '{ '{100, 101, 102}, '{200, 201, 202} };
  localparam int CUBE [2][2][2] = '{ '{ '{1, 2}, '{3, 4} }, '{ '{5, 6}, '{7, 8} } };

  localparam int P1 = TBL2[2][4];
  localparam int P2 = DESC2[1][3];
  localparam int P3 = CUBE[1][0][1];
  logic [TBL2[1][3]-1:0] wide_bus;

  initial begin
    $display("ND=%0d,%0d,%0d W=%0d", P1, P2, P3, $bits(wide_bus));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "ND=22,201,6 W=11\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, NonRefContainerArgSixtyFourBitHandleWidth) {
  auto res = CompileAndRun(R"sv(
module top;
  function automatic int sum_byte_q(input byte q[$]);
    int s = 0;
    foreach (q[i]) s += int'(q[i]);
    return s;
  endfunction

  function automatic int sum_nibble_da(input bit [3:0] da[]);
    int s = 0;
    foreach (da[i]) s += int'(da[i]);
    return s;
  endfunction

  function automatic int sum_nibble_aa(input bit [3:0] aa[string]);
    int s = 0;
    foreach (aa[k]) s += int'(aa[k]);
    return s;
  endfunction

  function automatic int sum_const_ref_nibble_da(const ref bit [3:0] da[]);
    int s = 0;
    foreach (da[i]) s += int'(da[i]);
    return s;
  endfunction

  initial begin
    automatic int churn[$];
    automatic byte bq[$];
    automatic bit [3:0] nda[];
    automatic bit [3:0] naa[string];
    // Push container handle IDs well past 256 so 4/8-bit truncation would corrupt handles.
    for (int i = 0; i < 300; i++) begin
      automatic int tmp[] = new[1];
      tmp[0] = i;
      churn.push_back(tmp[0]);
    end
    bq = '{8'sd10, 8'sd20, 8'sd30};
    nda = new[3];
    nda[0] = 4'd3; nda[1] = 4'd5; nda[2] = 4'd7;
    naa["a"] = 4'd9; naa["b"] = 4'd4;
    $display("SUM=%0d,%0d,%0d,%0d", sum_byte_q(bq), sum_nibble_da(nda), sum_nibble_aa(naa),
             sum_const_ref_nibble_da('{4'd3, 4'd5, 4'd7}));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "SUM=60,15,13,15\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, StructContainerFieldElementMemberChainReadWrite) {
  auto res = CompileAndRun(R"sv(
module top;
  typedef struct {
    logic [7:0] tag;
    int val;
  } sub_t;
  typedef struct {
    int lu;
    event ev;
    sub_t sub;
    logic [7:0] flags;
  } inner_t;
  typedef struct {
    inner_t inner_da[];
    inner_t inner_q[$];
    inner_t inner_aa[string];
  } outer_t;

  outer_t outer_s;
  event local_ev;
  int woken = 0;

  initial begin
    outer_s.inner_da = new[2];
    outer_s.inner_da[0].lu = 42;
    outer_s.inner_da[0].ev = local_ev;
    outer_s.inner_q.push_back('{lu: 1, ev: local_ev, sub: '{tag: 8'h00, val: 0}, flags: 8'h00});
    outer_s.inner_q.push_back('{lu: 2, ev: local_ev, sub: '{tag: 8'h00, val: 0}, flags: 8'h00});
    outer_s.inner_q[1].sub.tag = 8'hBE;
    outer_s.inner_q[1].sub.val = 99;
    outer_s.inner_aa["k"].flags[3:0] = 4'hA;
    outer_s.inner_aa["k"].flags[7:4] = 4'h5;

    fork
      begin
        @(outer_s.inner_da[0].ev);
        woken = 1;
      end
    join_none
    #1;
    -> outer_s.inner_da[0].ev;
    #1;
    $display("DA=%0d EV=%0d Q=%02h:%0d AA=%02h",
             outer_s.inner_da[0].lu, woken,
             outer_s.inner_q[1].sub.tag, outer_s.inner_q[1].sub.val,
             outer_s.inner_aa["k"].flags);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "DA=42 EV=1 Q=be:99 AA=5a\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, SubprogramLocalparamUnpackedStructLayout) {
  auto res = CompileAndRun(R"sv(
module top;
  typedef struct {
    int arr[2];
    logic [15:0] tag;
  } rec_t;

  function automatic int check_lp();
    localparam rec_t LP = '{ '{10, 20}, 16'h1234 };
    rec_t v;
    v = LP;
    if (LP.arr[0] != 10 || LP.arr[1] != 20 || LP.tag != 16'h1234) return -1;
    if (v.arr[0] != 10 || v.arr[1] != 20 || v.tag != 16'h1234) return -2;
    return v.arr[0] + v.arr[1] + int'(v.tag);
  endfunction

  initial begin
    $display("LP=%0d", check_lp());
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "LP=4690\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, UnpackedDimCapAboveOneMillion) {
  const std::string kSv = R"sv(
package cap_pkg;
  typedef byte huge_t [2000000];
  byte pkg_buf [2000000];
endpackage

module top;
  initial begin
    typedef byte blk_buf_t [2000000];
    $display("CAP=%0d", $size(cap_pkg::pkg_buf));
    $finish;
  end
endmodule
)sv";
  auto design = svpp::frontend::CompileString("unpacked_dim_cap_64m.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  bool found_pkg_buf = false;
  for (const auto& sig : design->signals) {
    if (sig.name == "cap_pkg::pkg_buf") {
      found_pkg_buf = true;
      EXPECT_EQ(sig.fixed_array_size, 2'000'000u);
    }
  }
  for (const auto& arr : design->arrays) {
    if (arr.name == "cap_pkg::pkg_buf" && !arr.dims.empty()) {
      found_pkg_buf = true;
      EXPECT_EQ(arr.dims[0].count, 2'000'000u);
    }
  }
  EXPECT_TRUE(found_pkg_buf);
}

TEST(SvppFrontendTypesArraysIeeeTest, PartialUnpackedStructArrayIndexing) {
  auto res = CompileAndRun(R"sv(
module top;
  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
  } pkt_t;
  typedef struct {
    logic [7:0] a;
    int b;
  } urec_t;
  typedef struct {
    pkt_t grid[2][2];
  } box_t;

  pkt_t arr2d[2][3];
  urec_t uarr2d[2][2];
  box_t bx;

  initial begin
    arr2d[1] = '{ '{8'h11, 8'h22}, '{8'h33, 8'h44}, '{8'h55, 8'h66} };
    uarr2d[0] = '{ '{8'hAA, 10}, '{8'hBB, 20} };
    bx.grid[1] = '{ '{8'h77, 8'h88}, '{8'h99, 8'hCC} };
    $display("P=%02h%02h,%02h%02h U=%02h:%0d,%02h:%0d B=%02h%02h,%02h%02h",
             arr2d[1][0].a, arr2d[1][0].b, arr2d[1][2].a, arr2d[1][2].b,
             uarr2d[0][0].a, uarr2d[0][0].b, uarr2d[0][1].a, uarr2d[0][1].b,
             bx.grid[1][0].a, bx.grid[1][0].b, bx.grid[1][1].a, bx.grid[1][1].b);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "P=1122,5566 U=aa:10,bb:20 B=7788,99cc\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, DpiExportFixedAndOpenArrayArgMetaPreservesElementLayout) {
  auto design = svpp::frontend::CompileString("dpi_export_array_meta.sv", R"sv(
module top;
  typedef struct packed {
    bit [63:0] hi;
    bit [31:0] lo;
  } wide_s_t;

  export "DPI-C" function sv_export_arrays;
  function void sv_export_arrays(
      input  logic [7:0]   a[4],
      output bit [127:0]   b[2],
      inout  wide_s_t      c[2],
      input  logic [15:0]  open_v[]);
    b[0] = {120'd0, a[0]};
    b[1] = {120'd0, a[3]};
    c[0].lo = c[0].lo + 32'd1;
  endfunction
endmodule
)sv");
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const svpp::ir::SimSubprogram* sub = nullptr;
  for (const auto& sp : design->subprograms) {
    if (sp.full_path.ends_with("sv_export_arrays")) {
      sub = &sp;
      break;
    }
  }
  ASSERT_NE(sub, nullptr);
  ASSERT_EQ(sub->args.size(), 4u);
  // `input logic [7:0] a[4]`: 8-bit 4-state element width (not clobbered to 64-bit handle).
  EXPECT_EQ(sub->args[0].width, 8u);
  EXPECT_TRUE(sub->args[0].four_state);
  EXPECT_FALSE(sub->args[0].dpi_fixed_dims.empty());
  // `output bit [127:0] b[2]`: 128-bit 2-state element width (not truncated to 64-bit).
  EXPECT_EQ(sub->args[1].width, 128u);
  EXPECT_FALSE(sub->args[1].four_state);
  EXPECT_FALSE(sub->args[1].dpi_fixed_dims.empty());
  // `inout wide_s_t c[2]`: 96-bit packed struct element width preserved.
  EXPECT_EQ(sub->args[2].width, 96u);
  EXPECT_FALSE(sub->args[2].four_state);
  EXPECT_FALSE(sub->args[2].dpi_fixed_dims.empty());
  // `input logic [15:0] open_v[]`: 16-bit 4-state open-array element metadata preserved.
  EXPECT_EQ(sub->args[3].width, 16u);
  EXPECT_TRUE(sub->args[3].four_state);
  EXPECT_TRUE(sub->args[3].is_open_array);
}

TEST(SvppFrontendTypesArraysIeeeTest, Const2dUnpackedStructParamDynamicNestedLoopIndices) {
  auto res = CompileAndRun(R"sv(
module top;
  typedef struct {
    string name;
    real gain;
    int code;
  } entry_t;

  localparam entry_t GRID[0:1][0:1] = '{
    '{ '{"r0c0", 1.25, 10}, '{"r0c1", 2.50, 20} },
    '{ '{"r1c0", 3.75, 30}, '{"r1c1", 4.50, 40} }
  };

  int row_calls = 0;
  int col_calls = 0;
  function automatic int next_row(int v);
    row_calls++;
    return v;
  endfunction
  function automatic int next_col(int v);
    col_calls++;
    return v;
  endfunction

  initial begin
    for (int i = 0; i < 2; i++) begin
      for (int j = 0; j < 2; j++) begin
        $display("G[%0d][%0d]=%s:%.2f:%0d",
                 i, j, GRID[i][j].name, GRID[i][j].gain, GRID[i][j].code);
      end
    end
    $display("SE=%s CALLS=%0d,%0d",
             GRID[next_row(1)][next_col(0)].name, row_calls, col_calls);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "G[0][0]=r0c0:1.25:10\n"
            "G[0][1]=r0c1:2.50:20\n"
            "G[1][0]=r1c0:3.75:30\n"
            "G[1][1]=r1c1:4.50:40\n"
            "SE=r1c0 CALLS=1,1\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, ClockingDrivenInputWireDoesNotCollapseParentVariable) {
  auto res = CompileAndRun(R"sv(
module drv_child(input logic clk, input wire [7:0] d);
  clocking cb @(posedge clk);
    output #0 d;
  endclocking
  initial begin
    @(cb);
    cb.d <= 8'hAA;
  end
endmodule

module top;
  logic clk = 0;
  logic [7:0] var_d = 8'h55;
  drv_child u_drv(.clk(clk), .d(var_d));

  always #5 clk = ~clk;
  initial begin
    #20;
    $display("VAR=%02h", var_d);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "VAR=55\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, StructContainerLazyInitMultiDimNestedAndSingleEvalIndex) {
  auto res = CompileAndRun(R"sv(
module top;
  typedef struct {
    int sub_aa[string];
  } nested_s_t;
  typedef struct {
    int aa_da[string][];
    nested_s_t aa_nested[string];
    int aa[string];
  } holder_t;

  holder_t s;
  holder_t arr[3];

  initial begin
    automatic int i = 0;
    // (a) Multi-dim container inside struct: inner dynamic array handle traced through GC churn.
    s.aa_da["k"] = new[3];
    s.aa_da["k"][0] = 11;
    s.aa_da["k"][1] = 22;
    s.aa_da["k"][2] = 33;
    for (int g = 0; g < 600; g++) begin
      automatic int junk[] = new[8];
      junk[0] = g;
    end
    // (b) Nested struct containers initialized outer-to-inner.
    s.aa_nested["k"].sub_aa["m"] = 77;
    s.aa_nested["k"].sub_aa["n"] = 88;
    // (c) Side-effecting index in container base evaluated strictly once.
    arr[i++].aa["k"] = 42;
    $display("DA=%0d,%0d,%0d NEST=%0d,%0d IDX=%0d VAL=%0d",
             s.aa_da["k"][0], s.aa_da["k"][1], s.aa_da["k"][2],
             s.aa_nested["k"].sub_aa["m"], s.aa_nested["k"].sub_aa["n"],
             i, arr[0].aa["k"]);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "DA=11,22,33 NEST=77,88 IDX=1 VAL=42\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, WholeArrayStructFieldDynamicPrefixGcAndInnerQueueCopy) {
  auto res = CompileAndRun(R"sv(
module top;
  class item_c;
    int id;
    function new(int v = 0);
      id = v;
    endfunction
  endclass

  typedef struct {
    int a[3];
    item_c objs[2];
    int m[2][2];
  } rec_t;

  rec_t s;
  int mat[2][3];

  initial begin
    automatic item_c da[];
    automatic int qq[$][$];
    for (int r = 0; r < 2; r++) begin
      s.a = '{(r + 1) * 10 + 1, (r + 1) * 10 + 2, (r + 1) * 10 + 3};
      mat[r] = s.a;
    end

    // Copy fixed array of class handles from struct into dynamic array, clear source, stress GC.
    s.objs[0] = new(101);
    s.objs[1] = new(202);
    da = s.objs;
    s.objs[0] = null;
    s.objs[1] = null;
    for (int g = 0; g < 600; g++) begin
      automatic item_c tmp = new(g);
      tmp.id += 1;
    end

    // Copy 2-D fixed array field into nested queue-of-queues preserving inner queue kind.
    s.m = '{ '{5, 6}, '{7, 8} };
    qq = s.m;
    qq[1].push_back(9);

    $display("MAT=%0d,%0d,%0d;%0d,%0d,%0d OBJ=%0d,%0d QQ=%0d,%0d,%0d",
             mat[0][0], mat[0][1], mat[0][2], mat[1][0], mat[1][1], mat[1][2],
             da[0].id, da[1].id, qq[0][0], qq[1][1], qq[1][2]);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "MAT=11,12,13;21,22,23 OBJ=101,202 QQ=5,8,9\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, NamedParamAndTypedefSizeCastsInStaticAndPureCrvFuncs) {
  svpp::frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  auto res = CompileAndRun(R"sv(
package cast_eval_pkg;
  localparam int PW = 6;
  typedef logic [7:0] u8_t;
  typedef logic signed [7:0] s8_t;

  class cfg_c #(parameter int N = 4);
    localparam int CW = N + 4;
    typedef logic [N-1:0] narrow_t;
  endclass

  class const_holder_c;
    localparam int C_LW = 10;
    localparam int C_CLS_W = cfg_c#(6)::CW'(16'h1234);
    localparam int C_PKG_W = cast_eval_pkg::PW'(16'h1234);
    localparam int C_TD_U = u8_t'(16'h1234);
    localparam int C_TD_S = s8_t'(8'hF0);
    localparam int C_SEXT = C_LW'(4'sb1110);
  endclass
endpackage

module top;
  import cast_eval_pkg::*;

  localparam int LW = 10;
  localparam int M_LW = LW'(16'h1234);
  localparam int M_PW = cast_eval_pkg::PW'(16'h1234);

  function automatic int eval_local_const_casts();
    localparam int FLW = 10;
    localparam int F_LW = FLW'(16'h1234);
    localparam int F_PW = cast_eval_pkg::PW'(16'h1234);
    localparam int F_CW = cfg_c#(6)::CW'(16'h1234);
    localparam int F_TD_U = u8_t'(16'h1234);
    localparam int F_TD_S = s8_t'(8'hF0);
    localparam int F_SEXT = FLW'(4'sb1110);
    return F_LW + F_PW + F_CW + F_TD_U + F_TD_S + F_SEXT;
  endfunction

  function automatic int mask_by_params(int unsigned v);
    localparam int FW = 5;
    int a = FW'(v);
    int b = cast_eval_pkg::PW'(v);
    int c = cfg_c#(4)::CW'(v);
    int d = u8_t'(v);
    return a + b + c + d;
  endfunction

  class crv_item_c;
    rand bit [15:0] x;
    constraint c_eq {
      x == 16'h01AB;
      mask_by_params(x) == (5'(16'h01AB) + 6'(16'h01AB) + 8'(16'h01AB) + 8'(16'h01AB));
    }
  endclass

  initial begin
    automatic crv_item_c it = new();
    automatic int ok = it.randomize();
    automatic int fsum = eval_local_const_casts();
    $display("STATIC=%0h,%0h,%0h,%0h,%0d,%0d MOD=%0h,%0h FSUM=%0d CRV=%0d,%04h",
             const_holder_c::C_CLS_W, const_holder_c::C_PKG_W, const_holder_c::C_TD_U,
             cfg_c#(6)::CW'(16'h1234), const_holder_c::C_TD_S, const_holder_c::C_SEXT,
             M_LW, M_PW, fsum, ok, it.x);
    $finish;
  end
endmodule
)sv", copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // FSUM = 0x234(564) + 0x34(52) + 0x234(564) + 0x34(52) + (-16) + (-2) = 1214.
  EXPECT_EQ(res->stdout_text,
            "STATIC=234,34,34,234,-16,-2 MOD=234,34 FSUM=1214 CRV=1,01ab\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, ChainedInferredReceiverMethodCallsAndAcl) {
  auto res = CompileAndRun(R"sv(
package recv_pkg;
  class base_c;
    int tag;
    function new(int t = 1);
      tag = t;
    endfunction
    virtual function int compute(int a = 10, int b = 20);
      return tag + a + b;
    endfunction
    static function int static_id(int scale = 2);
      return 7 * scale;
    endfunction
  endclass

  class derived_c extends base_c;
    function new(int t = 2);
      super.new(t);
    endfunction
    virtual function int compute(int a = 100, int b = 200);
      return tag * 10 + a + b;
    endfunction
    static function int static_id(int scale = 3);
      return 11 * scale;
    endfunction
  endclass

  typedef derived_c deriv_alias_t;
endpackage

module top;
  import recv_pkg::*;

  function automatic deriv_alias_t make_deriv(int t);
    deriv_alias_t d = new(t);
    return d;
  endfunction

  initial begin
    automatic base_c bh = make_deriv(4);
    deriv_alias_t q[$];
    deriv_alias_t q2d[$][$];
    int r1, r2, r3, r4, r5;
    q.push_back(make_deriv(5));
    q2d.push_back(q);
    q2d[0].push_back(make_deriv(6));
    // Chained call receiver with named arg + default arg.
    r1 = make_deriv(3).compute(.b(5));
    // Typedef-cast receiver with named arg + default arg.
    r2 = (deriv_alias_t'(bh)).compute(.b(7));
    // Static method on ternary of chained calls with default arg.
    r3 = (1 ? make_deriv(1) : make_deriv(2)).static_id();
    // Queue pop_front() chained into method call with default args.
    r4 = q.pop_front().compute(.b(1));
    // Container methods must still dispatch to queue built-ins, not element class.
    r5 = q2d[0].size();
    $display("R=%0d,%0d,%0d,%0d,%0d", r1, r2, r3, r4, r5);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // r1 = 3*10 + 100 + 5 = 135; r2 = 4*10 + 100 + 7 = 147;
  // r3 = 11 * 3 = 33; r4 = 5*10 + 100 + 1 = 151; r5 = 2.
  EXPECT_EQ(res->stdout_text, "R=135,147,33,151,2\n");

  // Negative IEEE §8.18 ACL check on inferred chained receiver.
  auto bad = CompileAndRun(R"sv(
module top;
  class box_c;
    local function int secret(int x = 1);
      return x + 41;
    endfunction
  endclass
  typedef box_c box_t;
  function automatic box_t make_box();
    box_t b = new();
    return b;
  endfunction
  initial begin
    $display("%0d", make_box().secret());
    $finish;
  end
endmodule
)sv");
  EXPECT_FALSE(bad.has_value());
}

TEST(SvppFrontendTypesArraysIeeeTest, MultiDimClassStaticArraysMethodsAndAcl) {
  auto res = CompileAndRun(R"sv(
module top;
  class base_c;
    static int mat[2][3];
    static int queues[2][$];
    static int flat_q[$];
    local static int loc_mat[2][2];
    protected static int prot_mat[2][2];

    function void init_local();
      loc_mat[1][0] = 77;
      this.loc_mat[1][1] = 88;
    endfunction

    function int read_local();
      return loc_mat[1][0] + this.loc_mat[1][1];
    endfunction
  endclass

  class child_c extends base_c;
    function void set_prot(base_c h);
      prot_mat[0][1] = 19;
      h.prot_mat[1][0] = 23;
    endfunction

    function int get_prot(base_c h);
      return prot_mat[0][1] + h.prot_mat[1][0];
    endfunction
  endclass

  initial begin
    automatic base_c obj = new();
    automatic child_c ch = new();
    int found[$];
    int idx[$];
    int s_cls, s_obj, s_flat;

    // Multi-dim static fixed array read/write via both handle and class scope.
    obj.mat[0][2] = 15;
    base_c::mat[1][1] = 25;

    // Indexed static queue array push_back, read/write, locator, reduction, and ordering methods.
    base_c::queues[0].push_back(30);
    obj.queues[0].push_back(10);
    obj.queues[0].push_back(20);
    obj.queues[0][1] = 12;
    base_c::queues[0].sort();
    s_cls = base_c::queues[0].sum();
    idx = base_c::queues[0].find_first_index(x) with (x == 20);
    found = obj.queues[0].find(x) with (x >= 20);

    obj.queues[1].push_back(5);
    obj.queues[1].push_back(9);
    obj.queues[1].rsort();
    s_obj = obj.queues[1].sum();

    base_c::flat_q.push_back(4);
    obj.flat_q.push_back(1);
    obj.flat_q.push_back(3);
    obj.flat_q.sort();
    s_flat = obj.flat_q.sum();

    obj.init_local();
    ch.set_prot(obj);

    $display("MAT=%0d,%0d Q0=%0d,%0d,%0d SUM=%0d,%0d,%0d IDX=%0d FND=%0d Q1=%0d,%0d FLAT=%0d,%0d ACL=%0d,%0d",
             base_c::mat[0][2], obj.mat[1][1],
             base_c::queues[0][0], obj.queues[0][1], obj.queues[0][2],
             s_cls, s_obj, s_flat, idx[0], found.size(),
             base_c::queues[1][0], obj.queues[1][1],
             base_c::flat_q[0], obj.flat_q[2],
             obj.read_local(), ch.get_prot(obj));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "MAT=15,25 Q0=12,20,30 SUM=62,14,8 IDX=1 FND=2 Q1=9,5 FLAT=1,4 ACL=165,42\n");

  // Negative IEEE §8.18 ACL checks: external read, write, and array methods on local/protected
  // static arrays must be rejected.
  auto bad_read = CompileAndRun(R"sv(
module top;
  class c;
    local static int m[2][2];
  endclass
  initial begin
    automatic c o = new();
    $display("%0d", o.m[0][1]);
    $finish;
  end
endmodule
)sv");
  EXPECT_FALSE(bad_read.has_value());

  auto bad_write = CompileAndRun(R"sv(
module top;
  class c;
    local static int m[2][2];
  endclass
  initial begin
    automatic c o = new();
    o.m[0][1] = 5;
    $finish;
  end
endmodule
)sv");
  EXPECT_FALSE(bad_write.has_value());

  auto bad_method_scoped = CompileAndRun(R"sv(
module top;
  class c;
    local static int q[2][$];
  endclass
  initial begin
    $display("%0d", c::q[0].sum());
    $finish;
  end
endmodule
)sv");
  EXPECT_FALSE(bad_method_scoped.has_value());

  auto bad_method_handle = CompileAndRun(R"sv(
module top;
  class c;
    protected static int q[2][$];
  endclass
  initial begin
    automatic c o = new();
    o.q[0].sort();
    $finish;
  end
endmodule
)sv");
  EXPECT_FALSE(bad_method_handle.has_value());
}

TEST(SvppFrontendTypesArraysIeeeTest, InoutPortPackedAndMixedStructArrayContinuousAssign) {
  auto res = CompileAndRun(R"sv(
package io_struct_pkg;
  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } nib_pair_t;
endpackage

module io_driver
  import io_struct_pkg::*;
(
  inout wire nib_pair_t [1:0] packed_bus,
  inout wire nib_pair_t single_pkt,
  inout wire nib_pair_t [1:0] mixed_arr [2]
);
  assign packed_bus[0] = '{hi: 4'hA, lo: 4'h5};
  assign packed_bus[1] = '{4'h3, 4'hC};
  assign single_pkt.hi = 4'h9;
  assign single_pkt.lo = 4'h6;
  assign mixed_arr[0][1] = '{hi: 4'h7, lo: 4'hE};
  assign mixed_arr[1][0] = '{4'hD, 4'h2};
endmodule

module top;
  import io_struct_pkg::*;
  wire nib_pair_t [1:0] pbus;
  wire nib_pair_t spkt;
  wire nib_pair_t [1:0] marr [2];

  io_driver u_drv(.packed_bus(pbus), .single_pkt(spkt), .mixed_arr(marr));

  initial begin
    #1;
    $display("PBUS=%0h,%0h;%0h,%0h SPKT=%0h,%0h MARR=%0h,%0h;%0h,%0h",
             pbus[0].hi, pbus[0].lo, pbus[1].hi, pbus[1].lo,
             spkt.hi, spkt.lo,
             marr[0][1].hi, marr[0][1].lo, marr[1][0].hi, marr[1][0].lo);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "PBUS=a,5;3,c SPKT=9,6 MARR=7,e;d,2\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, CastWidthIdentDirectScopeTypedefShadowingAndPackedLeafWidth) {
  auto res = CompileAndRun(R"sv(
package unimported_shadow_pkg;
  typedef logic [7:0] W;
endpackage

package val_pkg;
  localparam int T = 12;
endpackage

module top;
  import val_pkg::*;

  // Unimported package typedef `W` must NOT shadow module `localparam int W = 12`.
  localparam int W = 12;
  // Direct module typedef `T` (8-bit) must take precedence over imported `val_pkg::T = 12`.
  typedef logic [7:0] T;

  typedef logic [7:0] local_td_t;
  localparam int P = 12;

  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } nib_pair_t;
  typedef nib_pair_t [3:0] quad_pair_t;
  typedef logic [3:0][7:0] bytes4_t;

  function automatic int fn_param_shadows_outer_td(int x);
    localparam int T = 10;
    return T'(x);
  endfunction

  function automatic int fn_td_shadows_outer_param(int x);
    typedef logic [5:0] P;
    return P'(x);
  endfunction

  initial begin
    automatic logic [15:0] raw16 = 16'h1234;
    automatic logic [31:0] raw32 = 32'h12345678;
    automatic logic [31:0] raw_b = 32'hAABBCCDD;
    automatic logic [11:0] w_cast = W'(raw16);
    automatic logic [11:0] t_cast = T'(raw16);
    automatic int fn_p = fn_param_shadows_outer_td(32'h1234);
    automatic int fn_t = fn_td_shadows_outer_param(32'h1234);
    automatic logic [7:0] q_elem = (quad_pair_t'(raw32))[2];
    automatic logic [3:0] q_nib = (quad_pair_t'(raw32))[2][7:4];
    automatic logic [7:0] b_elem = (bytes4_t'(raw_b))[1];
    automatic logic [15:0] b_slice = (bytes4_t'(raw_b))[2:1];
    automatic logic [7:0] pat_elem = (bytes4_t'('{8'h11, 8'h22, 8'h33, 8'h44}))[2];

    $display("SHADOW=%0h,%0h,%0h,%0h PACKED=%02h,%01h,%02h,%04h,%02h",
             w_cast, t_cast, fn_p, fn_t, q_elem, q_nib, b_elem, b_slice, pat_elem);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // W'(16'h1234) = 12'h234; T'(16'h1234) = 8'h34; fn_p = 10'(32'sd4660) sign-extended = fffffe34;
  // fn_t = 6'h34 (unsigned typedef); q_elem = 8'h34; q_nib = 4'h3; b_elem = 8'hCC;
  // b_slice = 16'hBBCC; pat_elem = 8'h22.
  EXPECT_EQ(res->stdout_text, "SHADOW=234,34,fffffe34,34 PACKED=34,3,cc,bbcc,22\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, StaticTwoStateCastCoercesXzAndRejectsInvalidSizeWidth) {
  auto res = CompileAndRun(R"sv(
module top;
  typedef bit [3:0] b4_t;
  function automatic logic [3:0] get_coerced();
    localparam logic [3:0] R = b4_t'(4'b10xz);
    return R;
  endfunction
  localparam logic [3:0] MOD_R = b4_t'(4'b10xz);
  initial begin
    $display("R=%b,%b", MOD_R, get_coerced());
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "R=1000,1000\n");

  auto bad_zero = CompileAndRun(R"sv(
module top;
  function automatic int f();
    localparam int Z = 0;
    localparam int V = Z'(8'hAA);
    return V;
  endfunction
  initial begin
    $display("%0d", f());
    $finish;
  end
endmodule
)sv");
  EXPECT_FALSE(bad_zero.has_value());
}

TEST(SvppFrontendTypesArraysIeeeTest, DerivedLocalStaticAclConstSortAndStaticRealMatrix) {
  // Unqualified 2D static real matrix read/write inside class must preserve row handle & real leaf.
  auto ok_real = CompileAndRun(R"sv(
module top;
  class real_holder_c;
    static real s_mat[2][2];
    function void fill();
      s_mat[0][1] = 2.5;
      s_mat[1][0] = 3.25;
    endfunction
    function real total();
      return s_mat[0][1] + s_mat[1][0];
    endfunction
  endclass
  initial begin
    automatic real_holder_c h = new();
    h.fill();
    $display("REAL=%.2f", h.total());
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(ok_real.has_value()) << ok_real.error().Format();
  EXPECT_EQ(ok_real->stdout_text, "REAL=5.75\n");

  // Derived-class unqualified read of base `local static` 2D array must be rejected.
  auto bad_deriv_read = CompileAndRun(R"sv(
module top;
  class base_c;
    local static int loc_mat[2][2];
  endclass
  class child_c extends base_c;
    function int bad();
      return loc_mat[0][1];
    endfunction
  endclass
  initial begin
    automatic child_c c = new();
    $display("%0d", c.bad());
    $finish;
  end
endmodule
)sv");
  EXPECT_FALSE(bad_deriv_read.has_value());

  // Derived-class unqualified 1D write to base `local static` array must be rejected.
  auto bad_deriv_write = CompileAndRun(R"sv(
module top;
  class base_c;
    local static int loc_q[$];
  endclass
  class child_c extends base_c;
    function void bad();
      loc_q[0] = 5;
    endfunction
  endclass
  initial begin
    automatic child_c c = new();
    c.bad();
    $finish;
  end
endmodule
)sv");
  EXPECT_FALSE(bad_deriv_write.has_value());

  // Derived-class unqualified indexed `.sum()` on base `local static` array must be rejected.
  auto bad_deriv_sum = CompileAndRun(R"sv(
module top;
  class base_c;
    local static int loc_q[2][$];
  endclass
  class child_c extends base_c;
    function int bad();
      return loc_q[0].sum();
    endfunction
  endclass
  initial begin
    automatic child_c c = new();
    $display("%0d", c.bad());
    $finish;
  end
endmodule
)sv");
  EXPECT_FALSE(bad_deriv_sum.has_value());

  // Derived-class unqualified indexed `.sort()` on base `local static` array must be rejected.
  auto bad_deriv_sort = CompileAndRun(R"sv(
module top;
  class base_c;
    local static int loc_q[2][$];
  endclass
  class child_c extends base_c;
    function void bad();
      loc_q[0].sort();
    endfunction
  endclass
  initial begin
    automatic child_c c = new();
    c.bad();
    $finish;
  end
endmodule
)sv");
  EXPECT_FALSE(bad_deriv_sort.has_value());

  // Mutating `static const` indexed array via `.sort()` must be rejected (IEEE §8.19).
  auto bad_const_sort = CompileAndRun(R"sv(
module top;
  class holder_c;
    static const int c_arr[2][$] = '{ '{3, 1, 2}, '{6, 4, 5} };
  endclass
  initial begin
    holder_c::c_arr[0].sort();
    $finish;
  end
endmodule
)sv");
  EXPECT_FALSE(bad_const_sort.has_value());
}

TEST(SvppFrontendTypesArraysIeeeTest, ContainerMethodCollisionWithElementClassMethods) {
  auto res = CompileAndRun(R"sv(
module top;
  class item_c;
    int id;
    function new(int v = 0);
      id = v;
    endfunction
    function int size();
      return 999;
    endfunction
    function item_c pop_front();
      item_c r = new(888);
      return r;
    endfunction
  endclass

  class holder_c;
    static item_c grid[2][$];
  endclass

  typedef item_c item_q_t[$];

  function automatic item_c mk_item(int v);
    item_c r = new(v);
    return r;
  endfunction

  function automatic item_q_t get_items();
    item_q_t q;
    q.push_back(mk_item(11));
    q.push_back(mk_item(22));
    q.push_back(mk_item(33));
    return q;
  endfunction

  initial begin
    item_c q1[$];
    item_c q2[$];
    item_c q2d[$][$];
    item_c popped[$];
    automatic item_c scalar = new(7);
    int s_grid, s_tern, s_pop2d, s_call, s_scalar, id_pop1d;

    holder_c::grid[0].push_back(mk_item(1));
    holder_c::grid[0].push_back(mk_item(2));
    q1.push_back(mk_item(10));
    q2.push_back(mk_item(20));
    q2.push_back(mk_item(30));
    q2.push_back(mk_item(40));
    q2.push_back(mk_item(50));
    q2d.push_back(q2);

    s_grid = holder_c::grid[0].size();
    s_tern = (0 ? q1 : q2).size();
    popped = q2d.pop_front();
    s_pop2d = popped.size();
    s_call = get_items().size();
    s_scalar = scalar.size();
    id_pop1d = q1.pop_front().id;

    $display("S=%0d,%0d,%0d,%0d SC=%0d POP1=%0d",
             s_grid, s_tern, s_pop2d, s_call, s_scalar, id_pop1d);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "S=2,4,4,3 SC=999 POP1=10\n");

  // Direct chained `q2d.pop_front().size()` must NOT bind to element class `item_c::size`:
  // 1) Non-static `item_c::size(int required_arg)` would fail arg binding if mis-resolved.
  // 2) `static function int size()` would lower to `FuncCallIrExpr` instead of `HvlMethodCallIrExpr`.
  auto pop2d_design = svpp::frontend::CompileString("pop2d_chain.sv", R"sv(
module top;
  class item_c;
    function int size(int required_arg);
      return required_arg;
    endfunction
    function item_c pop_front();
      item_c r = new();
      return r;
    endfunction
  endclass
  class holder_c;
    static item_c grid[2][$];
  endclass
  initial begin
    item_c q2d[$][$];
    automatic holder_c h = new();
    int n1, n2;
    n1 = q2d.pop_front().size();
    n2 = h.grid[0].size();
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(pop2d_design.has_value()) << pop2d_design.error().Format();
  int size_calls = 0;
  for (const auto& proc : pop2d_design->processes) {
    if (!proc.body) continue;
    const auto* blk = std::get_if<svpp::ir::BlockIrStmt>(&proc.body->node);
    if (!blk) continue;
    for (const auto& st : blk->stmts) {
      const auto* as = std::get_if<svpp::ir::AssignIrStmt>(&st->node);
      if (!as || !as->rhs) continue;
      if (const auto* mc = svpp::ir::GetBoxedIf<svpp::ir::HvlMethodCallIrExpr>(as->rhs->node);
          mc != nullptr && mc->method == "size") {
        ++size_calls;
        EXPECT_FALSE(mc->static_subprogram_id.has_value());
      }
    }
  }
  EXPECT_EQ(size_calls, 2);

  auto pop2d_static_design = svpp::frontend::CompileString("pop2d_static_chain.sv", R"sv(
module top;
  class item_c;
    static function int size();
      return 999;
    endfunction
    function item_c pop_front();
      item_c r = new();
      return r;
    endfunction
  endclass
  initial begin
    item_c q2d[$][$];
    int n;
    n = q2d.pop_front().size();
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(pop2d_static_design.has_value()) << pop2d_static_design.error().Format();
  bool found_hvl_size = false;
  for (const auto& proc : pop2d_static_design->processes) {
    if (!proc.body) continue;
    const auto* blk = std::get_if<svpp::ir::BlockIrStmt>(&proc.body->node);
    if (!blk) continue;
    for (const auto& st : blk->stmts) {
      const auto* as = std::get_if<svpp::ir::AssignIrStmt>(&st->node);
      if (!as || !as->rhs) continue;
      EXPECT_FALSE(std::holds_alternative<svpp::ir::FuncCallIrExpr>(as->rhs->node));
      if (const auto* mc = svpp::ir::GetBoxedIf<svpp::ir::HvlMethodCallIrExpr>(as->rhs->node);
          mc != nullptr && mc->method == "size") {
        found_hvl_size = true;
        EXPECT_FALSE(mc->static_subprogram_id.has_value());
      }
    }
  }
  EXPECT_TRUE(found_hvl_size);
}

TEST(SvppFrontendTypesArraysIeeeTest, ReexportedPackageParamShadowsUnitTypedefAndCrvConstCast) {
  svpp::frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  auto res = CompileAndRun(R"sv(
typedef logic [7:0] W;

package leaf_param_pkg;
  localparam int W = 12;
endpackage

package reexport_pkg;
  import leaf_param_pkg::*;
  export leaf_param_pkg::*;
endpackage

module top;
  import reexport_pkg::*;

  function automatic int pure_const_cast(int unsigned v);
    return const'(v) + W'(v);
  endfunction

  class item_c;
    rand bit [15:0] x;
    constraint c {
      x == 16'h1234;
      pure_const_cast(x) == (16'h1234 + 12'h234);
    }
  endclass

  initial begin
    automatic logic [15:0] raw = 16'h1234;
    automatic logic [15:0] cast_v = W'(raw);
    automatic item_c it = new();
    automatic int ok = it.randomize();
    $display("REEXP=%0h CRV=%0d,%04h", cast_v, ok, it.x);
    $finish;
  end
endmodule
)sv", copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "REEXP=234 CRV=1,1234\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, StructFieldPackedDimsPeelingAssignPatterns) {
  auto res = CompileAndRun(R"sv(
module top;
  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
  } sub_t;

  typedef struct packed {
    sub_t [3:0] sub_arr;
  } pkt_t;

  typedef struct {
    sub_t [1:0] mat [2];
  } holder_t;

  typedef struct packed {
    logic [1:0][3:0][7:0] bytes;
  } frame_t;

  pkt_t pkt;
  pkt_t pkt_cont;
  sub_t echoed;
  holder_t h;
  frame_t f;

  assign pkt_cont.sub_arr[1] = '{a: 8'h9A, b: 8'hBC};

  initial begin
    pkt = '0;
    pkt.sub_arr[1] = '{a: 8'h12, b: 8'h34};
    echoed = (pkt.sub_arr[0] = '{a: 8'hDE, b: 8'hAD});

    h.mat[0][0] = '{a: 8'h11, b: 8'h22};
    h.mat[0][1] = '{a: 8'h56, b: 8'h78};
    h.mat[1][0] = '{a: 8'h33, b: 8'h44};

    f = '0;
    f.bytes[0] = '{8'h01, 8'h02, 8'h03, 8'h04};

    #1;
    $display("PKT=%02h,%02h,%02h,%02h,%02h,%02h,%04h",
             pkt.sub_arr[1].a, pkt.sub_arr[1].b,
             pkt.sub_arr[0].a, pkt.sub_arr[0].b,
             echoed.a, echoed.b,
             pkt.sub_arr[2]);
    $display("CONT=%02h,%02h", pkt_cont.sub_arr[1].a, pkt_cont.sub_arr[1].b);
    $display("MAT=%02h,%02h,%02h,%02h,%02h,%02h",
             h.mat[0][0].a, h.mat[0][0].b,
             h.mat[0][1].a, h.mat[0][1].b,
             h.mat[1][0].a, h.mat[1][0].b);
    $display("BYTES=%02h,%02h,%02h,%02h,%08h",
             f.bytes[0][3], f.bytes[0][2], f.bytes[0][1], f.bytes[0][0],
             f.bytes[1]);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "PKT=12,34,de,ad,de,ad,0000\n"
            "CONT=9a,bc\n"
            "MAT=11,22,56,78,33,44\n"
            "BYTES=01,02,03,04,00000000\n");
}

TEST(SvppFrontendTypesArraysIeeeTest, CompatClockingDrivenUndrivenParentLogicCoercion) {
  const std::string src = R"sv(
module drv_wire_child(input logic clk, input wire [7:0] d);
  clocking cb @(posedge clk);
    output #0 d;
  endclocking
  initial begin
    @(cb);
    cb.d <= 8'hAA;
  end
endmodule

interface drv_logic_if(input logic clk, input logic [7:0] d);
  clocking cb @(posedge clk);
    output #0 d;
  endclocking
  initial begin
    @(cb);
    cb.d <= 8'h5A;
  end
endinterface

interface drv_var_if(input logic clk, input var logic [7:0] d);
  clocking cb @(posedge clk);
    output #0 d;
  endclocking
  initial begin
    @(cb);
    cb.d <= 8'h6B;
  end
endinterface

module out_src_child(output logic [7:0] y);
  initial y = 8'h77;
endmodule

module top;
  logic clk = 0;
  logic [7:0] bus;
  logic [7:0] if_bus;
  logic [7:0] if_var_bus;
  logic [7:0] init_d = 8'h55;
  logic [7:0] proc_d;
  logic [7:0] child_out_d;
  logic [7:0] xmr_d;

  drv_wire_child u_undriven(.clk(clk), .d(bus));
  drv_logic_if u_if(.clk(clk), .d(if_bus));
  drv_var_if u_var_if(.clk(clk), .d(if_var_bus));
  drv_wire_child u_init(.clk(clk), .d(init_d));
  drv_wire_child u_proc(.clk(clk), .d(proc_d));
  out_src_child u_out(.y(child_out_d));
  drv_wire_child u_child_out(.clk(clk), .d(child_out_d));
  drv_wire_child u_xmr(.clk(clk), .d(xmr_d));

  always #5 clk = ~clk;

  initial begin
    proc_d = 8'h33;
    top.xmr_d = 8'h44;
    #20;
    $display("BUS=%02h IF=%02h IFV=%02h INIT=%02h PROC=%02h COUT=%02h XMR=%02h",
             bus, if_bus, if_var_bus, init_d, proc_d, child_out_d, xmr_d);
    $finish;
  end
endmodule
)sv";

  // Strict IEEE 1800-2023 §23.3.3.2 / §23.3.3.7.1 mode: parent `logic` variables never collapse.
  svpp::frontend::CompileOptions strict_opts;
  strict_opts.vcs_compat_ops = false;
  auto strict_res = CompileAndRun(src, strict_opts);
  ASSERT_TRUE(strict_res.has_value()) << strict_res.error().Format();
  EXPECT_EQ(strict_res->stdout_text, "BUS=xx IF=xx IFV=xx INIT=55 PROC=33 COUT=77 XMR=44\n");

  // Compatibility mode (`vcs_compat_ops`): provably undriven parent `logic` coerces cleanly,
  // while initialized, procedurally driven, child-output-driven, and XMR-driven variables do not.
  svpp::frontend::CompileOptions compat_opts;
  compat_opts.vcs_compat_ops = true;
  auto compat_design = svpp::frontend::CompileString("compat_clk_coercion.sv", src, compat_opts);
  ASSERT_TRUE(compat_design.has_value()) << compat_design.error().Format();
  const auto if_var_sid = compat_design->FindSignal("top.if_var_bus");
  ASSERT_TRUE(if_var_sid.has_value());
  EXPECT_EQ(compat_design->signals[if_var_sid->Index()].net_kind, svpp::NetKind::kVar);
  const auto bus_sid = compat_design->FindSignal("top.bus");
  ASSERT_TRUE(bus_sid.has_value());
  EXPECT_EQ(compat_design->signals[bus_sid->Index()].net_kind, svpp::NetKind::kWire);

  svpp::sim::Kernel kernel(*compat_design);
  auto compat_res = kernel.Run();
  ASSERT_TRUE(compat_res.has_value()) << compat_res.error().Format();
  EXPECT_EQ(compat_res->stdout_text, "BUS=aa IF=5a IFV=6b INIT=55 PROC=33 COUT=77 XMR=44\n");
}

}  // namespace
