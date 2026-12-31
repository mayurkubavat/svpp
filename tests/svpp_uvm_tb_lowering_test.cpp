// =============================================================================
// svpp_uvm_tb_lowering_test.cpp — End-to-End Frontend Lowering Regression Suite
// =============================================================================

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif

namespace {

using namespace svpp;

TEST(UvmTbLoweringTest, PackageAndClassLocalparamPartSelectAndConstArray) {
  constexpr std::string_view kSv = R"(
package base_cfg_pkg;
  localparam int CLUSTER_MSB = 15;
  localparam int CLUSTER_LSB = 8;
  localparam int WIN_WIDTH   = 4;
  localparam int CTRL_CODES [0:3] = '{32'h11, 32'h22, 32'h33, 32'h44};
endpackage

package mid_cfg_pkg;
  import base_cfg_pkg::*;
  export base_cfg_pkg::*;
  localparam int MID_BIAS = 5;
endpackage

package agent_mon_pkg;
  import mid_cfg_pkg::*;

  class base_mon;
    localparam int BASE_OFF = 3;
    int tag;
  endclass

  class sub_mon extends base_mon;
    function automatic int extract_and_lookup(logic [31:0] addr, int idx);
      logic [CLUSTER_MSB-CLUSTER_LSB:0] cluster_id;
      logic [WIN_WIDTH-1:0] win_bits;
      cluster_id = addr[CLUSTER_MSB:CLUSTER_LSB];
      win_bits   = addr[WIN_WIDTH-1:0];
      return int'(cluster_id) + int'(win_bits) + BASE_OFF + MID_BIAS + CTRL_CODES[idx];
    endfunction
  endclass
endpackage

module top;
  import agent_mon_pkg::*;
  initial begin
    sub_mon m;
    int r0, r2;
    m = new();
    // cluster_id=0x2A(42), win=0x5(5), BASE_OFF=3, MID_BIAS=5, CTRL_CODES[0]=0x11(17) => 72
    r0 = m.extract_and_lookup(32'h0000_2A05, 0);
    // cluster_id=0x10(16), win=0x3(3), BASE_OFF=3, MID_BIAS=5, CTRL_CODES[2]=0x33(51) => 78
    r2 = m.extract_and_lookup(32'h0000_1003, 2);
    $display("R0=%0d R2=%0d", r0, r2);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("pkg_cls_lparam.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "R0=72 R2=78\n");
}

TEST(UvmTbLoweringTest, MultiDimClassFieldForeachAndChainedIndexing) {
  constexpr std::string_view kSv = R"(
class lane_tracker;
  logic [3:0] lane_hold [2][2][2][2];
  int         qgrid [2][2][$];

  int         skip_cnt;

  function void fill_all();
    foreach (lane_hold[io, d, l, n]) begin
      lane_hold[io][d][l][n] = io * 8 + d * 4 + l * 2 + n;
    end
    foreach (qgrid[r, c]) begin
      qgrid[r][c].push_back(r * 10 + c + 1);
      qgrid[r][c].push_back(r * 10 + c + 100);
    end
  endfunction

  function int sum_all();
    int total = 0;
    foreach (lane_hold[io, d, l, n]) begin
      total += int'(lane_hold[io][d][l][n]);
    end
    return total;
  endfunction

  function int sum_skip_dim1();
    int total = 0;
    skip_cnt = 0;
    foreach (lane_hold[io, , l, n]) begin
      total += int'(lane_hold[io][1][l][n]);
      skip_cnt++;
    end
    return total;
  endfunction

  function int sum_qgrid();
    int total = 0;
    foreach (qgrid[r, c, k]) begin
      total += qgrid[r][c][k];
    end
    return total;
  endfunction
endclass

module top;
  initial begin
    lane_tracker tr;
    int ext_sum, sk;
    tr = new();
    tr.fill_all();
    ext_sum = 0;
    foreach (tr.lane_hold[a, b, c, d]) begin
      ext_sum += int'(tr.lane_hold[a][b][c][d]);
    end
    sk = tr.sum_skip_dim1();
    // sum(0..15)=120; IEEE §12.7.3 omits dim1 => 8 iters, (4+5+6+7+12+13+14+15)=76
    // qgrid entries: (1,100), (2,101), (11,110), (12,111) => 448
    $display("SUM=%0d SKIP=%0d CNT=%0d EXT=%0d Q=%0d CELL=%0d",
             tr.sum_all(), sk, tr.skip_cnt, ext_sum, tr.sum_qgrid(),
             tr.lane_hold[1][0][1][1]);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("md_class_foreach.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "SUM=120 SKIP=76 CNT=8 EXT=120 Q=448 CELL=11\n");

  // Negative check 1: 6 loop vars on 4 unpacked + 1 packed (= 5 total) dimensions must be rejected.
  constexpr std::string_view kBadSv = R"(
class bad_tracker;
  logic [3:0] arr4d [2][2][2][2];
  function void bad();
    foreach (arr4d[a, b, c, d, e, f]) begin
    end
  endfunction
endclass
module top;
  initial begin
    bad_tracker bt = new();
    bt.bad();
  end
endmodule
)";
  auto bad = frontend::CompileStringWithDiagnostics("md_class_foreach_bad.sv", std::string(kBadSv));
  EXPECT_TRUE(bad.diagnostics.HasErrors());

  // Negative check 2 (IEEE §12.7.3): omitting outer dim before dynamically-sized inner dim fails.
  constexpr std::string_view kBadDynSkipSv = R"(
class bad_dyn_skip;
  int qgrid [2][2][$];
  function void bad();
    foreach (qgrid[, , k]) begin
    end
  endfunction
endclass
module top;
  initial begin
    bad_dyn_skip b = new();
    b.bad();
  end
endmodule
)";
  auto bad_dyn = frontend::CompileStringWithDiagnostics("md_class_foreach_dyn_skip.sv",
                                                        std::string(kBadDynSkipSv));
  EXPECT_TRUE(bad_dyn.diagnostics.HasErrors());
}

TEST(UvmTbLoweringTest, GenerateForXmrToSameGenChildAndSibling) {
  constexpr std::string_view kSv = R"(
interface mon_if;
  logic [7:0] tag;
endinterface

module lane_leaf #(parameter int ID = 0);
  logic       rd_valid;
  logic [7:0] payload;
  assign rd_valid = (ID % 2 == 1) ? 1'b1 : 1'b0;
  assign payload  = 8'hA0 + ID[7:0];
endmodule

module sink_mod;
  logic [3:0] rd_valid_vec;
  logic [7:0] arr_bus [0:3];
endmodule

module top;
  sink_mod u_sink();

  for (genvar x = 0; x < 4; x++) begin : g_lane_x
    lane_leaf #(.ID(x)) u_leaf();
    mon_if u_mon_if();
    assign u_sink.rd_valid_vec[x] = u_leaf.rd_valid;
    assign u_sink.arr_bus[x]      = u_leaf.payload;
    assign u_mon_if.tag           = u_leaf.payload;
  end

  initial begin
    #1;
    $display("VEC=%b ARR=%h_%h_%h_%h MON=%h_%h",
             u_sink.rd_valid_vec,
             u_sink.arr_bus[0], u_sink.arr_bus[1], u_sink.arr_bus[2], u_sink.arr_bus[3],
             g_lane_x[1].u_mon_if.tag, g_lane_x[3].u_mon_if.tag);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("gen_xmr.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "VEC=1010 ARR=a0_a1_a2_a3 MON=a1_a3\n");
}

TEST(UvmTbLoweringTest, PackedStructMemberInoutPortConnection) {
  constexpr std::string_view kSv = R"(
typedef struct packed {
  logic [3:0] hi;
  logic       pad_a;
  logic       pad_b;
  logic [1:0] lo;
} pad_bus_t;

module pad_io_cell(
  inout wire       PAD_A,
  inout wire [1:0] PAD_HI
);
  assign PAD_A  = 1'b1;
  assign PAD_HI = 2'b10;
endmodule

module mid_wrap(
  inout wire pad_bus_t ext_bus
);
  pad_io_cell u_pad(
    .PAD_A (ext_bus.pad_a),
    .PAD_HI(ext_bus.hi[2:1])
  );
endmodule

module top;
  wire pad_bus_t top_bus;
  assign top_bus.hi[3] = 1'b1;
  assign top_bus.hi[0] = 1'b1;
  assign top_bus.pad_b = 1'b0;
  assign top_bus.lo    = 2'b01;

  mid_wrap u_mid(.ext_bus(top_bus));

  initial begin
    #1;
    // hi={1,1,0,1}=4'hd, pad_a=1, pad_b=0, lo=2'b01 => 8'b1101_1001 = 8'hd9
    $display("BUS=%h HI=%h A=%b B=%b LO=%b",
             top_bus, top_bus.hi, top_bus.pad_a, top_bus.pad_b, top_bus.lo);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("inout_struct.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "BUS=d9 HI=d A=1 B=0 LO=01\n");
}

#ifdef SVPP_HAS_FC4SC
TEST(UvmTbLoweringTest, CoverpointCallingPackageAndClassFunction) {
  constexpr std::string_view kSv = R"(
package rate_cov_pkg;
  function automatic int calc_rate_bucket(int bytes);
    return bytes / 10;
  endfunction

  class rate_cov;
    int desc;

    function automatic int double_bucket(int v);
      return calc_rate_bucket(v) * 2;
    endfunction

    covergroup cg_rate;
      cp_pkg: coverpoint calc_rate_bucket(desc) {
        bins low  = {1};
        bins high = {2};
      }
      cp_cls: coverpoint double_bucket(desc) {
        bins b2 = {2};
        bins b4 = {4};
      }
    endgroup

    function new();
      cg_rate = new();
    endfunction
  endclass
endpackage

module top;
  import rate_cov_pkg::*;
  initial begin
    rate_cov rc;
    real p1, p2;
    rc = new();
    rc.desc = 15;
    rc.cg_rate.sample();
    p1 = rc.cg_rate.get_inst_coverage();
    rc.desc = 25;
    rc.cg_rate.sample();
    p2 = rc.cg_rate.get_inst_coverage();
    $display("P1=%.1f P2=%.1f", p1, p2);
  end
endmodule
)";

  frontend::CompileOptions opts;
  opts.features.enable_coverage = true;
  auto compiled = frontend::CompileStringWithDiagnostics("cov_pkg_fn.sv", std::string(kSv), opts);
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  auto cov = fc4sc_adapter::CreateFc4scCollector();
  ASSERT_NE(cov, nullptr);
  sim::Kernel kernel(*compiled.design);
  kernel.SetCoverageCollector(cov.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "P1=50.0 P2=100.0\n");
}
#endif

#ifdef SVPP_HAS_CRAVE
TEST(UvmTbLoweringTest, ImplicitSuperPrePostRandomizeAndQueueInsideConstraint) {
  constexpr std::string_view kSv = R"(
class base_policy;
  rand bit [7:0] rand_route;
endclass

class derived_policy extends base_policy;
  int pre_hits = 0;
  int post_hits = 0;

  function void pre_randomize();
    super.pre_randomize();
    pre_hits++;
  endfunction

  function void post_randomize();
    super.post_randomize();
    post_hits++;
  endfunction
endclass

class route_cfg;
  int lcl_route_q[$];
endclass

class route_seq;
  route_cfg config_h;

  function new();
    config_h = new();
  endfunction

  function int run_check();
    derived_policy pol;
    int ok_empty;
    int ok_nonempty;
    int all_valid;
    pol = new();
    // 1. Empty queue: (size > 0) -> (rand_route inside {q}) must still be SAT.
    ok_empty = pol.randomize() with {
      (config_h.lcl_route_q.size() > 0) -> (rand_route inside {config_h.lcl_route_q});
    };
    if (!ok_empty) return -1;

    // 2. Non-empty queue: every solve must pick strictly from {0x1A, 0x2B, 0x3C}.
    config_h.lcl_route_q.push_back(8'h1A);
    config_h.lcl_route_q.push_back(8'h2B);
    config_h.lcl_route_q.push_back(8'h3C);
    all_valid = 1;
    for (int i = 0; i < 12; i++) begin
      ok_nonempty = pol.randomize() with {
        (config_h.lcl_route_q.size() > 0) -> (rand_route inside {config_h.lcl_route_q});
      };
      if (!ok_nonempty) return -2;
      if (pol.rand_route != 8'h1A && pol.rand_route != 8'h2B && pol.rand_route != 8'h3C) begin
        all_valid = 0;
      end
    end
    $display("PRE=%0d POST=%0d VALID=%0d", pol.pre_hits, pol.post_hits, all_valid);
    return all_valid;
  endfunction
endclass

module top;
  initial begin
    route_seq sq;
    int rc;
    sq = new();
    rc = sq.run_check();
    $display("RC=%0d", rc);
  end
endmodule
)";

  frontend::CompileOptions opts;
  opts.features.enable_crv = true;
  auto compiled =
      frontend::CompileStringWithDiagnostics("prepost_q_inside.sv", std::string(kSv), opts);
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  auto solver = crave_adapter::CreateCraveSolver();
  ASSERT_NE(solver, nullptr);
  sim::Kernel kernel(*compiled.design);
  kernel.SetConstraintSolver(solver.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "PRE=13 POST=13 VALID=1\nRC=1\n");
}

TEST(UvmTbLoweringTest, LocalScopeQueueInsideConstraintShadowing) {
  constexpr std::string_view kSv = R"(
class cfg_c;
  int lcl_route_q[$];
endclass

class pkt_c;
  rand bit [7:0] x;
  int q[$];
  cfg_c cfg;
  function new();
    q.push_back(8'h11);
    cfg = new();
    cfg.lcl_route_q.push_back(8'h99);
  endfunction
endclass

class seq_c;
  cfg_c cfg;
  function new();
    cfg = new();
    cfg.lcl_route_q.push_back(8'h33);
    cfg.lcl_route_q.push_back(8'hCC);
  endfunction

  function int run();
    pkt_c p = new();
    int q[$];
    int ok_id = 1;
    int ok_mem = 1;
    q.push_back(8'h55);
    q.push_back(8'hAA);
    for (int i = 0; i < 10; i++) begin
      if (!p.randomize() with { x inside {local::q}; }) return -1;
      if (p.x != 8'h55 && p.x != 8'hAA) ok_id = 0;
    end
    for (int i = 0; i < 10; i++) begin
      if (!p.randomize() with {
            (local::cfg.lcl_route_q.size() > 0) -> (x inside {local::cfg.lcl_route_q});
          }) return -2;
      if (p.x != 8'h33 && p.x != 8'hCC) ok_mem = 0;
    end
    $display("ID=%0d MEM=%0d", ok_id, ok_mem);
    return (ok_id && ok_mem) ? 1 : 0;
  endfunction
endclass

module top;
  initial begin
    seq_c s;
    s = new();
    $display("RC=%0d", s.run());
  end
endmodule
)";

  frontend::CompileOptions opts;
  opts.features.enable_crv = true;
  auto compiled =
      frontend::CompileStringWithDiagnostics("local_q_inside.sv", std::string(kSv), opts);
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  auto solver = crave_adapter::CreateCraveSolver();
  ASSERT_NE(solver, nullptr);
  sim::Kernel kernel(*compiled.design);
  kernel.SetConstraintSolver(solver.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "ID=1 MEM=1\nRC=1\n");
}
#endif

TEST(UvmTbLoweringTest, PackageImportNonTransitiveAndExportStar) {
  constexpr std::string_view kSv = R"(
package pkg_a;
  localparam int X = 1;
endpackage

package pkg_b;
  import pkg_a::*;
  localparam int Y = X + 10;
endpackage

package pkg_c;
  localparam int X = 2;
endpackage

package pkg_d;
  import pkg_a::*;
  export *::*;
  localparam int Z = X + 20;
endpackage

module m_reexp(output int r);
  import pkg_d::*;
  assign r = X;
endmodule

module top;
  import pkg_b::*;
  import pkg_c::*;
  int r;
  m_reexp u_r(.r(r));
  initial begin
    #1;
    $display("X=%0d Y=%0d R=%0d", X, Y, r);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("pkg_export_star.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "X=2 Y=11 R=1\n");
}

TEST(UvmTbLoweringTest, ClassFieldAndModuleSignalShadowImportedConstArray) {
  constexpr std::string_view kSv = R"(
package shadow_pkg;
  localparam int idx = 0;
  localparam int T [0:3] = '{10, 20, 30, 40};
  localparam int mask [0:3] = '{10, 20, 30, 40};
endpackage

package reader_pkg;
  import shadow_pkg::*;
  class reader_c;
    int idx = 2;
    function int get_t();
      return T[idx];
    endfunction
  endclass
endpackage

module top;
  import shadow_pkg::*;
  import reader_pkg::*;
  int idx = 2;
  logic [3:0] mask = 4'b1010;
  initial begin
    reader_c c;
    c = new();
    $display("C=%0d M=%0d BIT=%0d", c.get_t(), T[idx], int'(mask[1]));
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("shadow_const_array.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "C=30 M=30 BIT=1\n");
}

TEST(UvmTbLoweringTest, ConstArrayOobAndNarrowSignedIndex) {
  constexpr std::string_view kSv = R"(
package oob_pkg;
  localparam int T [2:5] = '{11, 22, 33, 44};
  localparam int U [254:255] = '{77, 88};
endpackage

module top;
  import oob_pkg::*;
  initial begin
    int i;
    byte neg;
    i = 0;
    neg = -1;
    $display("COOB=%0d DOOB=%0d TNEG=%0d UNEG=%0d OK=%0d", T[0], T[i], T[neg], U[neg], T[2]);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("const_arr_oob.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "COOB=0 DOOB=0 TNEG=0 UNEG=0 OK=11\n");
}

TEST(UvmTbLoweringTest, OutOfRangeStructMemberInoutSliceRejected) {
  constexpr std::string_view kSv = R"(
typedef struct packed {
  logic [3:0] hi;
  logic       pad_a;
  logic       pad_b;
  logic [1:0] lo;
} pad_bus_t;

module io_cell(inout wire [2:0] PAD);
  assign PAD = 3'b101;
endmodule

module mid_wrap(inout wire pad_bus_t ext_bus);
  io_cell u_io(.PAD(ext_bus.lo[2:0]));
endmodule

module top;
  wire pad_bus_t top_bus;
  mid_wrap u_mid(.ext_bus(top_bus));
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("inout_struct_oob.sv", std::string(kSv));
  EXPECT_TRUE(compiled.diagnostics.HasErrors());
}

TEST(UvmTbLoweringTest, StructPackedFieldForeachInModuleAndClassMethod) {
  constexpr std::string_view kSv = R"(
typedef struct packed {
  logic [7:0] vec_field;
  logic [7:4] hi_nib;
  logic [0:3] asc_nib;
} pkt_t;

class struct_foreach_c;
  pkt_t cls_s;

  function automatic int inspect(pkt_t arg_s);
    pkt_t loc_s;
    int arg_iters = 0, arg_mask = 0;
    int loc_iters = 0, loc_mask = 0;
    int cls_iters = 0, cls_mask = 0;
    loc_s = arg_s;
    foreach (arg_s.vec_field[i]) begin
      arg_iters++;
      if (arg_s.vec_field[i]) arg_mask |= (1 << i);
    end
    foreach (loc_s.hi_nib[i]) begin
      loc_iters++;
      if (loc_s.hi_nib[i]) loc_mask |= (1 << i);
    end
    foreach (cls_s.vec_field[i]) begin
      cls_iters++;
      if (cls_s.vec_field[i]) cls_mask |= (1 << i);
    end
    $display("CLS=%0d:%0d,%0d:%0d,%0d:%0d",
             arg_iters, arg_mask, loc_iters, loc_mask, cls_iters, cls_mask);
    return arg_iters + loc_iters + cls_iters;
  endfunction
endclass

typedef struct_foreach_c alias_c;

module top;
  pkt_t mod_s;
  initial begin
    struct_foreach_c obj;
    alias_c h;
    automatic int mod_iters = 0, mod_pop = 0, mod_mask = 0;
    automatic int hi_ord = 0, hi_mask = 0;
    automatic int asc_ord = 0, asc_mask = 0;
    automatic int ext_iters = 0, ext_mask = 0;
    automatic int alias_iters = 0, alias_mask = 0;
    automatic int cls_tot = 0;

    mod_s.vec_field = 8'hB2;
    mod_s.hi_nib    = 4'b1010;
    mod_s.asc_nib   = 4'b1001;

    foreach (mod_s.vec_field[i]) begin
      mod_iters++;
      if (mod_s.vec_field[i]) begin
        mod_pop++;
        mod_mask |= (1 << i);
      end
    end
    foreach (mod_s.hi_nib[i]) begin
      hi_ord = hi_ord * 10 + i;
      if (mod_s.hi_nib[i]) hi_mask |= (1 << i);
    end
    foreach (mod_s.asc_nib[i]) begin
      asc_ord = asc_ord * 10 + i;
      if (mod_s.asc_nib[i]) asc_mask |= (1 << i);
    end

    obj = new();
    obj.cls_s.vec_field = 8'h5A;
    obj.cls_s.hi_nib    = 4'b0110;
    obj.cls_s.asc_nib   = 4'b0000;
    cls_tot = obj.inspect(mod_s);

    foreach (obj.cls_s.hi_nib[k]) begin
      ext_iters++;
      if (obj.cls_s.hi_nib[k]) ext_mask |= (1 << k);
    end

    h = obj;
    foreach (h.cls_s.hi_nib[k]) begin
      alias_iters++;
      if (h.cls_s.hi_nib[k]) alias_mask |= (1 << k);
    end

    $display("MOD=%0d:%0d:%0d HI=%0d:%0d ASC=%0d:%0d EXT=%0d:%0d AL=%0d:%0d TOT=%0d",
             mod_iters, mod_pop, mod_mask, hi_ord, hi_mask,
             asc_ord, asc_mask, ext_iters, ext_mask, alias_iters, alias_mask, cls_tot);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("struct_packed_foreach.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text,
            "CLS=8:178,4:160,8:90\n"
            "MOD=8:4:178 HI=7654:160 ASC=123:9 EXT=4:96 AL=4:96 TOT=20\n");
}

TEST(UvmTbLoweringTest, UnpackedStructArrayAndNestedChainForeach) {
  constexpr std::string_view kSv = R"(
typedef struct packed {
  logic [7:0] vec;
  logic [3:0] tag;
} inner_pkt_t;

typedef struct {
  logic [7:0] arr_field [4];
  int         rng_field [2:4];
  inner_pkt_t inner;
} outer_u_t;

module top;
  outer_u_t outer;

  function automatic int sum_struct_arg(outer_u_t s);
    int acc = 0;
    foreach (s.arr_field[i]) acc += int'(s.arr_field[i]);
    foreach (s.inner.vec[b]) if (s.inner.vec[b]) acc += (1 << b);
    return acc;
  endfunction

  initial begin
    automatic int arr_iters = 0, arr_sum = 0;
    automatic int rng_iters = 0, rng_ord = 0, rng_sum = 0;
    automatic int nested_iters = 0, nested_mask = 0;
    automatic int sub_iters = 0, sub_mask = 0;
    automatic int fn_res = 0;

    outer.arr_field[0] = 8'd10;
    outer.arr_field[1] = 8'd20;
    outer.arr_field[2] = 8'd30;
    outer.arr_field[3] = 8'd40;
    outer.rng_field[2] = 5;
    outer.rng_field[3] = 7;
    outer.rng_field[4] = 9;
    outer.inner.vec    = 8'hC3;
    outer.inner.tag    = 4'h5;

    foreach (outer.arr_field[i]) begin
      arr_iters++;
      arr_sum += int'(outer.arr_field[i]);
    end
    foreach (outer.rng_field[i]) begin
      rng_iters++;
      rng_ord = rng_ord * 10 + i;
      rng_sum += outer.rng_field[i];
    end
    foreach (outer.inner.vec[b]) begin
      nested_iters++;
      if (outer.inner.vec[b]) nested_mask |= (1 << b);
    end
    foreach (outer.arr_field[1][b]) begin
      sub_iters++;
      if (outer.arr_field[1][b]) sub_mask |= (1 << b);
    end
    fn_res = sum_struct_arg(outer);

    $display("ARR=%0d:%0d RNG=%0d:%0d:%0d NEST=%0d:%0d SUB=%0d:%0d FN=%0d",
             arr_iters, arr_sum, rng_iters, rng_ord, rng_sum,
             nested_iters, nested_mask, sub_iters, sub_mask, fn_res);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("unpacked_struct_foreach.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "ARR=4:100 RNG=3:234:21 NEST=8:195 SUB=8:20 FN=295\n");
}

TEST(UvmTbLoweringTest, SubIndexedPackedVectorAndHierSignalForeach) {
  constexpr std::string_view kSv = R"(
typedef struct packed {
  logic [1:0][7:4] lanes;
} lane_s_t;

typedef struct packed {
  logic [3:0] hi;
  logic [3:0] lo;
} byte_pair_t;

typedef struct packed {
  byte_pair_t [1:0] subs;
  logic [3:0]       tag;
} wrap_subs_t;

module sub_mod;
  logic [1:0][7:4] mat;
endmodule

module top;
  sub_mod u_sub();
  lane_s_t ls;
  wrap_subs_t ws;
  logic [7:4] nib;

  initial begin
    automatic int sub1_iters = 0, sub1_ord = 0, sub1_mask = 0;
    automatic int mat2d_iters = 0, mat2d_ones = 0;
    automatic int ls_iters = 0, ls_ord = 0, ls_mask = 0;
    automatic int nib_iters = 0, nib_mask = 0;
    automatic int ws_iters = 0, ws_ord = 0, ws_sum = 0;
    automatic int ws2d_iters = 0, ws2d_ones = 0;
    automatic int ws1_iters = 0, ws1_mask = 0;

    u_sub.mat[0] = 4'b1010;
    u_sub.mat[1] = 4'b1100;
    ls.lanes[0]  = 4'b0011;
    ls.lanes[1]  = 4'b1010;
    ws.subs[0]   = 8'h3C;
    ws.subs[1]   = 8'hA5;
    ws.tag       = 4'h9;
    nib          = 4'b1001;

    foreach (u_sub.mat[1][i]) begin
      sub1_iters++;
      sub1_ord = sub1_ord * 10 + i;
      if (u_sub.mat[1][i]) sub1_mask |= (1 << i);
    end
    foreach (u_sub.mat[r, c]) begin
      mat2d_iters++;
      if (u_sub.mat[r][c]) mat2d_ones++;
    end
    foreach (ls.lanes[1][i]) begin
      ls_iters++;
      ls_ord = ls_ord * 10 + i;
      if (ls.lanes[1][i]) ls_mask |= (1 << i);
    end
    foreach (nib[i]) begin
      nib_iters++;
      if (nib[i]) nib_mask |= (1 << i);
    end
    foreach (ws.subs[i]) begin
      ws_iters++;
      ws_ord = ws_ord * 10 + i;
      ws_sum += int'(ws.subs[i]);
    end
    foreach (ws.subs[i, b]) begin
      ws2d_iters++;
      if (ws.subs[i][b]) ws2d_ones++;
    end
    foreach (ws.subs[1][b]) begin
      ws1_iters++;
      if (ws.subs[1][b]) ws1_mask |= (1 << b);
    end

    $display("SUB1=%0d:%0d:%0d MAT2D=%0d:%0d LS=%0d:%0d:%0d NIB=%0d:%0d",
             sub1_iters, sub1_ord, sub1_mask, mat2d_iters, mat2d_ones,
             ls_iters, ls_ord, ls_mask, nib_iters, nib_mask);
    $display("WS=%0d:%0d:%0d WS2D=%0d:%0d WS1=%0d:%0d",
             ws_iters, ws_ord, ws_sum, ws2d_iters, ws2d_ones, ws1_iters, ws1_mask);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("sliced_packed_foreach.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text,
            "SUB1=4:7654:192 MAT2D=8:4 LS=4:7654:160 NIB=4:144\n"
            "WS=2:10:225 WS2D=16:8 WS1=8:165\n");
}

#ifdef SVPP_HAS_FC4SC
TEST(UvmTbLoweringTest, CoverpointClassMethodInferredAutoBinWidth) {
  constexpr std::string_view kSv = R"(
class narrow_cov;
  logic [1:0] mode;
  function automatic logic [1:0] get_mode();
    return mode;
  endfunction
  covergroup cg;
    cp_mode: coverpoint get_mode();
  endgroup
  function new();
    cg = new();
  endfunction
endclass

module top;
  initial begin
    narrow_cov nc;
    real p1, p2;
    nc = new();
    nc.mode = 2'd1;
    nc.cg.sample();
    p1 = nc.cg.get_inst_coverage();
    nc.mode = 2'd2;
    nc.cg.sample();
    p2 = nc.cg.get_inst_coverage();
    $display("P1=%.1f P2=%.1f", p1, p2);
  end
endmodule
)";

  frontend::CompileOptions opts;
  opts.features.enable_coverage = true;
  auto compiled =
      frontend::CompileStringWithDiagnostics("cov_cls_width.sv", std::string(kSv), opts);
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  auto cov = fc4sc_adapter::CreateFc4scCollector();
  ASSERT_NE(cov, nullptr);
  sim::Kernel kernel(*compiled.design);
  kernel.SetCoverageCollector(cov.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "P1=25.0 P2=50.0\n");
}
#endif

TEST(UvmTbLoweringTest, PureVirtualParameterizedSubscriberPolymorphicDispatch) {
  constexpr std::string_view kSv = R"(
typedef struct packed {
  logic [7:0] tag;
  logic [7:0] val;
} sub_pkt_t;

class my_txn;
  int id;
  int payload;
  string label;
  function new(int i = 0, int p = 0, string l = "");
    id = i;
    payload = p;
    label = l;
  endfunction
endclass

virtual class sub_base #(type T = int);
  pure virtual function void write(T t);
  pure virtual function T echo_with_meta(T t, int scale = 3, string tag = "def",
                                         output int out_val, inout int io_val, ref int acc);
  pure virtual function int sum_queue(int q[$], ref int rq[$]);
  pure virtual function sub_pkt_t bump_struct(sub_pkt_t p);

  function void dispatch(T t);
    write(t);
  endfunction
endclass

class my_sub extends sub_base#(my_txn);
  int seen_count;
  int last_id;
  int last_payload;
  string last_label;

  function new();
    seen_count = 0;
    last_id = -1;
    last_payload = -1;
    last_label = "none";
  endfunction

  virtual function void write(my_txn t);
    if (t != null) begin
      seen_count++;
      last_id = t.id;
      last_payload = t.payload;
      last_label = t.label;
    end else begin
      seen_count = -999;
    end
  endfunction

  virtual function my_txn echo_with_meta(my_txn t, int scale = 3, string tag = "def",
                                         output int out_val, inout int io_val, ref int acc);
    my_txn res;
    if (t == null) begin
      out_val = -1;
      return null;
    end
    out_val = t.payload * scale;
    io_val = io_val + t.id;
    acc = acc + scale;
    res = new(t.id + 100, out_val, tag);
    return res;
  endfunction

  virtual function int sum_queue(int q[$], ref int rq[$]);
    int s = 0;
    foreach (q[i]) s += q[i];
    rq.push_back(s);
    return s;
  endfunction

  virtual function sub_pkt_t bump_struct(sub_pkt_t p);
    sub_pkt_t r = p;
    r.tag = p.tag + 8'd1;
    r.val = p.val + 8'd10;
    return r;
  endfunction
endclass

module top;
  initial begin
    my_sub concrete;
    sub_base#(my_txn) bh;
    my_txn t1, t2, ret_t;
    automatic int ov = 0, iov = 5, racc = 2;
    int q_in[$];
    int q_ref[$];
    automatic int qsum = 0;
    automatic int chained_id = 0;
    sub_pkt_t pin, pout;

    concrete = new();
    bh = concrete;
    t1 = new(7, 11, "alpha");
    t2 = new(9, 13, "beta");

    bh.write(t1);
    $display("W1=%0d:%0d:%0d:%s", concrete.seen_count, concrete.last_id,
             concrete.last_payload, concrete.last_label);

    bh.dispatch(t2);
    $display("W2=%0d:%0d:%0d:%s", concrete.seen_count, concrete.last_id,
             concrete.last_payload, concrete.last_label);

    chained_id = bh.echo_with_meta(t1, , , ov, iov, racc).id;
    $display("DEF=%0d:%0d:%0d:%0d", chained_id, ov, iov, racc);

    ret_t = bh.echo_with_meta(t2, 4, "custom", ov, iov, racc);
    $display("EXP=%0d:%0d:%s:%0d:%0d:%0d",
             ret_t.id, ret_t.payload, ret_t.label, ov, iov, racc);

    q_in = '{2, 4, 6};
    q_ref = '{10};
    qsum = bh.sum_queue(q_in, q_ref);
    $display("Q=%0d:%0d:%0d", qsum, q_ref.size(), q_ref[1]);

    pin.tag = 8'd5;
    pin.val = 8'd20;
    pout = bh.bump_struct(pin);
    $display("ST=%0d:%0d", pout.tag, pout.val);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("pure_virtual_sub_poly.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text,
            "W1=1:7:11:alpha\n"
            "W2=2:9:13:beta\n"
            "DEF=107:33:12:5\n"
            "EXP=109:52:custom:52:21:9\n"
            "Q=12:2:12\n"
            "ST=6:30\n");
}

TEST(UvmTbLoweringTest, InterfaceClassAndNonParamPureVirtualPolymorphicCalls) {
  constexpr std::string_view kSv = R"(
class item_c;
  int code;
  function new(int c = 0);
    code = c;
  endfunction
endclass

virtual class worker_base;
  pure virtual function int compute(int a, int b = 10, output int doubled);
endclass

interface class i_consumer #(type T = int);
  pure virtual function void accept(T item, string note = "ok", ref int count);
  pure virtual function T make_item(int seed);
endclass

interface class i_alpha;
  pure virtual function int alpha_fn(int x, int y = 2);
endclass

interface class i_beta;
  pure virtual function int beta_fn(int x, inout int acc);
endclass

interface class i_combined extends i_alpha, i_beta;
endclass

class concrete_impl extends worker_base implements i_consumer#(item_c), i_combined;
  int last_code;
  string last_note;

  virtual function int compute(int a, int b = 10, output int doubled);
    doubled = (a + b) * 2;
    return a + b;
  endfunction

  virtual function void accept(item_c item, string note = "ok", ref int count);
    if (item != null) begin
      last_code = item.code;
      last_note = note;
      count = count + 1;
    end else begin
      last_code = -1;
    end
  endfunction

  virtual function item_c make_item(int seed);
    item_c obj = new(seed * 3);
    return obj;
  endfunction

  virtual function int alpha_fn(int x, int y = 2);
    return x * y;
  endfunction

  virtual function int beta_fn(int x, inout int acc);
    acc = acc + x;
    return acc;
  endfunction
endclass

module top;
  initial begin
    automatic concrete_impl impl = new();
    automatic worker_base wb = impl;
    automatic i_consumer#(item_c) ic = impl;
    automatic i_combined comb = impl;
    automatic item_c it = new(42);
    automatic int dbl = 0, cnt = 3, acc = 10;
    int r1, r2, r3, r4, made_code;

    r1 = wb.compute(5, , dbl);
    ic.accept(it, , cnt);
    made_code = ic.make_item(8).code;
    r2 = comb.alpha_fn(6);
    r3 = comb.alpha_fn(6, 5);
    r4 = comb.beta_fn(7, acc);

    $display("WB=%0d:%0d IC=%0d:%s:%0d:%0d COMB=%0d:%0d:%0d:%0d",
             r1, dbl, impl.last_code, impl.last_note, cnt, made_code, r2, r3, r4, acc);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("iface_class_poly.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "WB=15:30 IC=42:ok:4:24 COMB=12:30:17:17\n");
}

TEST(UvmTbLoweringTest, CrossPackageSubscriberQueueBroadcastAndRefHandleArgs) {
  constexpr std::string_view kSv = R"(
package mini_uvm_pkg;
  virtual class subscriber #(type T = int);
    pure virtual function void write(T t);
    pure virtual function void exchange(inout T t, output string tag);
  endclass

  class analysis_port #(type T = int);
    subscriber#(T) subs[$];
    function void connect(subscriber#(T) s);
      subs.push_back(s);
    endfunction
    function void write(T t);
      foreach (subs[i]) subs[i].write(t);
    endfunction
  endclass
endpackage

package user_pkg;
  import mini_uvm_pkg::*;

  class bus_txn;
    int addr;
    int data;
    function new(int a = 0, int d = 0);
      addr = a;
      data = d;
    endfunction
  endclass

  class scoreboard extends subscriber#(bus_txn);
    int total_data;
    int rx_count;
    function new();
      total_data = 0;
      rx_count = 0;
    endfunction
    virtual function void write(bus_txn t);
      if (t != null) begin
        rx_count++;
        total_data += t.addr + t.data;
      end else begin
        rx_count = -100;
      end
    endfunction
    virtual function void exchange(inout bus_txn t, output string tag);
      if (t != null) begin
        t = new(t.addr + 1, t.data + 2);
        tag = "swapped";
      end else begin
        tag = "null";
      end
    endfunction
  endclass
endpackage

module top;
  import mini_uvm_pkg::*;
  import user_pkg::*;
  initial begin
    automatic analysis_port#(bus_txn) ap = new();
    automatic scoreboard sb1 = new();
    automatic scoreboard sb2 = new();
    automatic subscriber#(bus_txn) bh = sb1;
    automatic bus_txn tx = new(10, 25);
    automatic string tag = "";
    ap.connect(sb1);
    ap.connect(sb2);
    ap.write(tx);
    bh.exchange(tx, tag);
    $display("SB=%0d:%0d,%0d:%0d EX=%0d:%0d:%s",
             sb1.rx_count, sb1.total_data, sb2.rx_count, sb2.total_data,
             tx.addr, tx.data, tag);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("cross_pkg_subscriber.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "SB=1:35,1:35 EX=11:27:swapped\n");
}

TEST(UvmTbLoweringTest, InterfaceClassMultiLevelMultipleInheritance) {
  constexpr std::string_view kSv = R"(
interface class IA;
  pure virtual function int a();
endclass

interface class IB;
  pure virtual function int b();
endclass

interface class IC extends IA, IB;
endclass

interface class ID extends IC;
endclass

class Impl implements ID;
  int base_val;
  function new(int v);
    base_val = v;
  endfunction
  virtual function int a();
    return base_val + 1;
  endfunction
  virtual function int b();
    return base_val + 2;
  endfunction
endclass

module top;
  initial begin
    automatic Impl obj = new(40);
    automatic ID hd = obj;
    automatic IC hc = hd;
    automatic IA ha = hd;
    automatic IB hb = hd;
    $display("ID=%0d:%0d IC=%0d:%0d AB=%0d:%0d",
             hd.a(), hd.b(), hc.a(), hc.b(), ha.a(), hb.b());
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("iface_class_multilevel.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "ID=41:42 IC=41:42 AB=41:42\n");
}

}  // namespace
