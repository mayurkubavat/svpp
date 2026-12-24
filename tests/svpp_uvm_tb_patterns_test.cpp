// =============================================================================
// svpp_uvm_tb_patterns_test.cpp — End-to-End Regressions for 7 UVM TB Patterns
// Covers wire net initializers (enum/struct/array/strength), root-module XMR
// from packages, nested parameterized class specializations (config_db ->
// resource), enum for-loop self-.first() init, $size(obj.array_field),
// localparam string eval/index/cmp, inherited CRV target fields & pure package
// function inlining in constraints, and assoc-key / multi-dim foreach.
// =============================================================================

#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

namespace {

using namespace svpp;

std::string RunPatternSv(std::string_view sv, const char* filename, bool enable_crv = false) {
  frontend::CompileOptions copts;
  copts.features.enable_crv = enable_crv;
  auto compiled = frontend::CompileStringWithDiagnostics(filename, std::string(sv), copts);
  if (compiled.diagnostics.HasErrors()) {
    std::string errs;
    for (const auto& d : compiled.diagnostics.Diagnostics()) {
      errs += d.message + "\n";
    }
    ADD_FAILURE() << "Compile failed for " << filename << ":\n" << errs;
    return {};
  }
  if (!compiled.design.has_value()) {
    ADD_FAILURE() << "Missing design for " << filename;
    return {};
  }
  sim::Kernel kernel(*compiled.design);
#ifdef SVPP_HAS_CRAVE
  std::unique_ptr<sim::ConstraintSolver> solver;
  if (enable_crv) {
    solver = crave_adapter::CreateCraveSolver();
    kernel.SetConstraintSolver(solver.get());
  }
#endif
  auto res = kernel.Run();
  if (!res.has_value()) {
    ADD_FAILURE() << "Sim failed for " << filename << ": " << res.error().message;
    return {};
  }
  return res->stdout_text;
}

TEST(UvmTbPatternsTest, WireNetInitializersEnumStructArrayAndStrength) {
  constexpr std::string_view kSv = R"(
module top;
  logic sel;
  logic [3:0] a, b;
  logic [7:0] x, y;
  logic drv;

  wire enum logic [1:0] { S0 = 2'd0, S1 = 2'd1, S2 = 2'd2 } we = sel ? S2 : S1;
  wire struct packed { logic [3:0] hi; logic [3:0] lo; } ws = '{a, b};
  wire [7:0] warr[0:1] = '{x, y};
  wire (strong1, pull0) w_str = drv;

  initial begin
    sel = 1'b0; a = 4'h3; b = 4'h7; x = 8'h11; y = 8'h22; drv = 1'b1;
    #1;
    $display("T0=%0d,%0h,%0h,%02h,%02h,%0b", we, ws.hi, ws.lo, warr[0], warr[1], w_str);
    sel = 1'b1; a = 4'hA; b = 4'h5; x = 8'h88; y = 8'h99; drv = 1'b0;
    #1;
    $display("T1=%0d,%0h,%0h,%02h,%02h,%0b", we, ws.hi, ws.lo, warr[0], warr[1], w_str);
  end
endmodule
)";
  EXPECT_EQ(RunPatternSv(kSv, "wire_net_inits.sv"), "T0=1,3,7,11,22,1\nT1=2,a,5,88,99,0\n");
}

TEST(UvmTbPatternsTest, RootModuleXmrFromPackagesReadWriteEventAndVif) {
  constexpr std::string_view kSv = R"(
interface bus_if;
  logic [7:0] data;
endinterface

package pkg_xmr;
  function automatic int read_and_bump();
    int prev = tb_top.u_sub.val;
    tb_top.u_sub.val = prev + 8'h10;
    tb_top.u_sub.q[0] = tb_top.u_sub.q[0] + 5;
    return prev;
  endfunction

  class probe_c;
    virtual bus_if vif;
    task run_probe();
      int old_v;
      vif = tb_top.u_bus;
      @(posedge tb_top.clk);
      old_v = read_and_bump();
      vif.data = 8'hCC;
      $display("OLD=%02h NEW=%02h Q0=%0d VIF=%02h", old_v, tb_top.u_sub.val, tb_top.u_sub.q[0],
               tb_top.u_bus.data);
    endtask
  endclass
endpackage

module sub_m;
  logic [7:0] val = 8'h25;
  int q[$] = '{10, 20};
endmodule

module tb_top;
  logic clk = 1'b0;
  bus_if u_bus();
  sub_m u_sub();
  initial begin
    #5 clk = 1'b1;
    #5 clk = 1'b0;
  end
  initial begin
    automatic pkg_xmr::probe_c p = new();
    p.run_probe();
  end
endmodule
)";
  EXPECT_EQ(RunPatternSv(kSv, "pkg_root_xmr.sv"), "OLD=25 NEW=35 Q0=15 VIF=cc\n");
}

TEST(UvmTbPatternsTest, NestedParameterizedClassSpecializationsConfigDbToResource) {
  constexpr std::string_view kSv = R"(
package nested_spec_pkg;
  class my_cfg_t;
    int lanes;
    string tag;
    function new(int l = 0, string t = "");
      lanes = l;
      tag = t;
    endfunction
  endclass

  class rsrc_c #(type T = int);
    T val;
    static function rsrc_c#(T) make(T v);
      rsrc_c#(T) r = new();
      r.val = v;
      return r;
    endfunction
    function T read();
      return val;
    endfunction
  endclass

  class pool_c #(type K = string, type V = int);
    V items[K];
    function void add(K k, V v);
      items[k] = v;
    endfunction
    function V get(K k);
      return items[k];
    endfunction
  endclass

  class rsrc_db_c #(type T = int);
    typedef rsrc_c#(T) rsrc_t;
    static pool_c#(string, rsrc_c#(T)) m_pool;
    static function void ensure_pool();
      if (m_pool == null) m_pool = new();
    endfunction
  endclass

  class cfg_db_impl_c #(type T = int);
    static function void put_item(pool_c#(string, rsrc_c#(T)) p, string k, T v);
      rsrc_c#(T) r = rsrc_c#(T)::make(v);
      p.add(k, r);
    endfunction
    static function T get_item(pool_c#(string, rsrc_c#(T)) p, string k);
      rsrc_c#(T) r = p.get(k);
      return r.read();
    endfunction
  endclass

  class cfg_db_c #(type T = int) extends rsrc_db_c#(T);
    extern static function void set(string k, T v);
    static function T get(string k);
      rsrc_t r;
      ensure_pool();
      r = m_pool.get(k);
      return cfg_db_impl_c#(T)::get_item(m_pool, k);
    endfunction
  endclass

  function void cfg_db_c::set(string k, T v);
    ensure_pool();
    cfg_db_impl_c#(T)::put_item(m_pool, k, v);
  endfunction
endpackage

module top;
  import nested_spec_pkg::*;
  initial begin
    automatic my_cfg_t c = new(8, "fabric");
    automatic my_cfg_t got;
    cfg_db_c#(my_cfg_t)::set("main", c);
    got = cfg_db_c#(my_cfg_t)::get("main");
    $display("CFG=%0d,%s", got.lanes, got.tag);
  end
endmodule
)";
  EXPECT_EQ(RunPatternSv(kSv, "nested_cfg_db_rsrc.sv"), "CFG=8,fabric\n");
}

TEST(UvmTbPatternsTest, EnumForLoopSelfFirstInitAndMethods) {
  constexpr std::string_view kSv = R"(
module top;
  typedef enum logic [1:0] { NORTH = 2'd0, EAST = 2'd1, SOUTH = 2'd2, WEST = 2'd3 } edge_t;
  initial begin
    automatic edge_t single = single.first();
    automatic string names = "";
    automatic int cnt = 0;
    for (edge_t side = side.first(); cnt < side.num(); side = side.next()) begin
      if (cnt > 0) names = {names, ","};
      names = {names, side.name()};
      cnt++;
    end
    $display("S=%s N=%0d LIST=%s", single.name(), cnt, names);
  end
endmodule
)";
  EXPECT_EQ(RunPatternSv(kSv, "enum_for_self_first.sv"),
            "S=NORTH N=4 LIST=NORTH,EAST,SOUTH,WEST\n");

  constexpr std::string_view kBadSv = R"(
module top;
  typedef enum logic [1:0] { NORTH = 2'd0, EAST = 2'd1 } edge_t;
  initial begin
    for (edge_t side = side.num(); side != EAST; side = side.next()) begin
    end
  end
endmodule
)";
  const auto bad_res =
      frontend::CompileStringWithDiagnostics("enum_for_bad_init.sv", std::string(kBadSv));
  EXPECT_TRUE(bad_res.diagnostics.HasErrors());
  bool saw_enum_err = false;
  for (const auto& d : bad_res.diagnostics.Diagnostics()) {
    if (d.message.find("enum") != std::string::npos) {
      saw_enum_err = true;
    }
  }
  EXPECT_TRUE(saw_enum_err);

  constexpr std::string_view kForInitWithSv = R"(
module top;
  initial begin
    automatic int q[$] = '{1, -2, 3, 4};
    automatic int acc = 0;
    for (int i = q.sum() with (item > 0 ? item : 0); i < 11; i++) begin
      acc += i;
    end
    $display("ACC=%0d", acc);
  end
endmodule
)";
  EXPECT_EQ(RunPatternSv(kForInitWithSv, "for_init_with_locator.sv"), "ACC=27\n");
}

TEST(UvmTbPatternsTest, ArrayQueriesOnClassObjectMembersAndStaticFields) {
  constexpr std::string_view kSv = R"(
package obj_arr_q_pkg;
  class inner_c;
    int fix_arr[5];
  endclass
  typedef int row_t[4];
  class holder_c;
    int fix_arr[4];
    logic [7:0] mat2d[2][3];
    logic [3:0][7:0] p2d;
    int dyn_q[$];
    int dyn_arr[];
    string s_field;
    static int static_arr[6];
    static row_t static_mat[2];
    inner_c inner;
    function new();
      inner = new();
      dyn_q = '{10, 20, 30};
      dyn_arr = new[7];
      s_field = "hello";
    endfunction
    function void self_check();
      $display("SELF=%0d,%0d,%0d", $size(this.fix_arr), $size(fix_arr), $dimensions(p2d));
    endfunction
  endclass
  class derived_holder_c extends holder_c;
  endclass
endpackage

module top;
  import obj_arr_q_pkg::*;
  initial begin
    automatic holder_c h = new();
    automatic derived_holder_c dh = new();
    h.self_check();
    $display("OBJ=%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d",
             $size(h.fix_arr), $low(h.fix_arr), $high(h.fix_arr),
             $size(h.mat2d, 1), $size(h.mat2d, 2), $unpacked_dimensions(h.mat2d),
             $size(h.dyn_q), $size(h.dyn_arr), $size(h.s_field),
             $size(h.inner.fix_arr), $size(h.static_arr),
             $size(dh.static_arr), $size(derived_holder_c::static_arr),
             $size(holder_c::static_mat, 1), $size(holder_c::static_mat, 2));
  end
endmodule
)";
  EXPECT_EQ(RunPatternSv(kSv, "obj_member_array_queries.sv"),
            "SELF=4,4,2\nOBJ=4,0,3,2,3,2,3,7,5,5,6,6,6,2,4\n");
}

TEST(UvmTbPatternsTest, LocalparamStringEvalConcatFormatIndexAndRelCmp) {
  constexpr std::string_view kSv = R"(
localparam string U_PFX = "unit";
localparam string U_TAG = {U_PFX, "_0"};

package str_lp_pkg;
  localparam string BASE = "alpha";
  localparam string COPY = BASE;
  localparam string JOINED = {BASE, "_", "beta"};
  localparam string REP = {2{"ab"}};
  localparam string FMT = $sformatf("%s_%0d", BASE, 7);
  localparam string FMT_PAD = $sformatf("%04d_%4h", -5, 32'h0000_00ab);
  localparam string UP = BASE.toupper();
  localparam string SUB = JOINED.substr(0, 4);
  localparam string NAMES[2] = '{BASE, JOINED};

  class cfg_str_c;
    localparam string C_BASE = BASE;
    localparam string C_FULL = {C_BASE, "_cls"};
    localparam string C_FMT = $sformatf("%s:%0d", C_BASE, 9);
    localparam int EQ_OK = (C_BASE == "alpha") ? 1 : 0;
    localparam int LT_OK = (C_BASE < "beta") ? 1 : 0;
    localparam int LEN_V = C_BASE.len();
    static function string tag(string p = C_FULL);
      return p;
    endfunction
  endclass
endpackage

module top;
  import str_lp_pkg::*;
  initial begin
    localparam string L_STR = {COPY, "_loc"};
    automatic string a = "apple";
    automatic string b = "banana";
    $display("S=%s,%s,%s,%s,%s,%s,%s,%s", U_TAG, JOINED, REP, FMT, FMT_PAD, UP, SUB, NAMES[1]);
    $display("C=%s,%s,%0d,%0d,%0d,%0d,%s", cfg_str_c::tag(), cfg_str_c::C_FMT, cfg_str_c::EQ_OK,
             cfg_str_c::LT_OK, cfg_str_c::LEN_V, int'(BASE[0]), L_STR);
    $display("CMP=%0d,%0d,%0d,%0d", (a < b), (a <= a), (b > a), (a >= b));
  end
endmodule
)";
  EXPECT_EQ(RunPatternSv(kSv, "localparam_string_full.sv"),
            "S=unit_0,alpha_beta,abab,alpha_7,-005_00ab,ALPHA,alpha,alpha_beta\n"
            "C=alpha_cls,alpha:9,1,1,5,97,alpha_loc\n"
            "CMP=1,1,1,0\n");
}

#ifdef SVPP_HAS_CRAVE
TEST(UvmTbPatternsTest, InheritedCrvTargetFieldsAndPurePackageFuncInConstraint) {
  constexpr std::string_view kSv = R"(
package crv_pure_pkg;
  function automatic logic [7:0] helper_add(logic [7:0] x);
    int mask = 8'hFF;
    return logic'(mask == 255) ? (x + 8'd1) : 8'hEE;
  endfunction

  function automatic logic [7:0] mix_byte(logic [7:0] x, logic [7:0] bias);
    logic [7:0] acc = x ^ bias;
    if (acc[0]) begin
      acc = helper_add(acc);
    end else begin
      acc = acc + 8'd2;
    end
    for (int i = 0; i < 2; i++) begin
      acc = acc + 8'd1;
    end
    begin
      logic [7:0] acc = 8'hFF;
      acc = acc - 8'd1;
    end
    return acc;
  endfunction

  function automatic logic [7:0] shift_casez(logic [7:0] v);
    logic signed [7:0] sv = -8'sd128;
    logic [7:0] sh = sv >>> 4'd1;
    casez (v)
      4'b10??: return 8'h11;
      4'b01x1: return 8'h22;
      default: return sh;
    endcase
  endfunction

  class base_txn;
    rand logic [7:0] dest;
    rand logic [15:0] addr;
  endclass

  class ext_txn extends base_txn;
    rand logic [7:0] tag;
    static function logic [7:0] helper_add(logic [7:0] x);
      return x + 8'h50;
    endfunction
  endclass

  class base_seq #(type REQ = base_txn);
    REQ req;
    function REQ get_item();
      return req;
    endfunction
  endclass

  class my_seq extends base_seq#(ext_txn);
    function void run_seq();
      REQ tx = new();
      int ok = 1;
      req = new();
      ok &= tx.randomize() with {
        dest == 8'h2A;
        addr == 16'h1004;
        tag == crv_pure_pkg::mix_byte(dest, 8'h03);
      };
      ok &= get_item().randomize() with {
        dest == 8'hF8;
        addr == 16'h2008;
        tag == crv_pure_pkg::shift_casez(dest);
      };
      $display("OK=%0d TX=%02h,%04h,%02h REQ=%02h,%04h,%02h", ok, tx.dest, tx.addr, tx.tag,
               req.dest, req.addr, req.tag);
    endfunction
  endclass
endpackage

module top;
  import crv_pure_pkg::*;
  initial begin
    automatic my_seq s = new();
    s.run_seq();
  end
endmodule
)";
  // dest = 0x2A, bias = 0x03 => acc = 0x29 (acc[0]==1) => +1 = 0x2A => +2 (loop) = 0x2C
  // dest = 0xF8 does NOT match 4'b10?? (upper bits nonzero) => default: 8'sh80 >>> 4'd1 == 8'hC0
  EXPECT_EQ(RunPatternSv(kSv, "crv_inherited_and_pure_fn.sv", /*enable_crv=*/true),
            "OK=1 TX=2a,1004,2c REQ=f8,2008,c0\n");
}
#endif

TEST(UvmTbPatternsTest, AssocArrayTypedefKeysXzGuardsNestedLvalAndMultiDimForeach) {
  constexpr std::string_view kSv = R"(
module top;
  typedef string skey_t;
  typedef enum logic [1:0] { E0 = 2'd0, E1 = 2'd1, E2 = 2'd2 } ekey_t;

  int mod_sm[skey_t];
  int mod_em[ekey_t];
  logic [3:0] mat[2][2];
  int mod_q2[$][$];

  class c_packed;
    logic [1:0][3:0] p2d;
  endclass

  initial begin
    automatic int loc_sm[skey_t];
    automatic int loc_im[int];
    automatic int loc_aa2[string][string];
    automatic int loc_aa_int[string][int];
    automatic int loc_q2[$][$];
    automatic logic [1:0][3:0] lp2d = {4'hA, 4'h5};
    automatic c_packed cp = new();
    automatic logic [31:0] xk = 32'bx;
    automatic int bit_sum = 0, row_sum = 0, lp_sum = 0, cp_sum = 0, aa2_sum = 0;

    mod_sm["k1"] = 11;
    mod_em[E2] = 22;
    loc_sm["k2"] = 33;
    loc_im[0] = 44;
    if (loc_im.exists(xk)) loc_im[0] = 999;
    loc_im.delete(xk);

    mod_q2.push_back('{1, 2});
    mod_q2[0][1] = 25;
    loc_q2.push_back('{3, 4});
    loc_q2[0][1] = 45;

    mat[0][0] = 4'b0011; mat[0][1] = 4'b0101;
    mat[1][0] = 4'b1000; mat[1][1] = 4'b0001;
    foreach (mat[i, j, b]) bit_sum += int'(mat[i][j][b]);
    foreach (mat[0][j]) row_sum += int'(mat[0][j]);

    cp.p2d = {4'h3, 4'hC};
    foreach (lp2d[i, j]) lp_sum += int'(lp2d[i][j]);
    foreach (cp.p2d[i, j]) cp_sum += int'(cp.p2d[i][j]);

    loc_aa2["r0"]["c0"] = 7;
    loc_aa2["r0"]["c1"] = 8;
    loc_aa_int["xrow"][xk] = 99;
    foreach (loc_aa2[k1, k2]) aa2_sum += loc_aa2[k1][k2];

    $display("A=%0d,%0d,%0d,%0d Q=%0d,%0d F=%0d,%0d,%0d,%0d,%0d X=%0d",
             mod_sm["k1"], mod_em[E2], loc_sm["k2"], loc_im[0],
             mod_q2[0][1], loc_q2[0][1],
             bit_sum, row_sum, lp_sum, cp_sum, aa2_sum, loc_aa_int.exists("xrow"));
  end
endmodule
)";
  // bit_sum: 2+2+1+1 = 6; row_sum: 3+5 = 8; lp_sum: popcount(0xA5)=4; cp_sum: popcount(0x3C)=4;
  // aa2_sum: 15; loc_aa_int["xrow"][xk]=99 must NOT allocate outer "xrow"
  EXPECT_EQ(RunPatternSv(kSv, "assoc_keys_nested_lval_foreach.sv"),
            "A=11,22,33,44 Q=25,45 F=6,8,4,4,15 X=0\n");
}

}  // namespace
