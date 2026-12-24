// =============================================================================
// svpp_uvm_spec_localparam_crv_test.cpp — End-to-End Regressions for:
//   - RAII class/pkg context recovery on static-init errors (no cascading leaks)
//   - Nested parameterized class specializations (wide vector, packed struct,
//     parameterized virtual interface, parameterized class, generate/typedefs)
//   - Class/function/package localparam evaluation (bit-slices, concat/replicate,
//     const-struct members, assign patterns, bit-vector sysfuncs, pure const
//     functions, dependent defaults, array localparams, inherited params)
//   - CRV inline randomize() target static/array params, scoped receivers,
//     multi-dim foreach + solve..before, chained pure package functions, and
//     enum-keyed associative array local literals.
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

std::string RunSv(std::string_view sv, const char* filename, bool enable_crv = false) {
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

TEST(UvmSpecLocalparamCrvTest, StaticInitErrorRecoveryDoesNotLeakClassOrPkgContext) {
  constexpr std::string_view kSv = R"(
package err_pkg;
  localparam int BASE_VAL = 8'h2A;

  class broken_static_c;
    static int bad_init = missing_symbol_for_recovery_test;
  endclass

  function automatic int read_top_wire();
    return top.w_plain;
  endfunction
endpackage

module top;
  import err_pkg::*;
  wire [7:0] w_plain = BASE_VAL;
  wire [7:0] w_arr[0:1];
  genvar gi;
  generate
    for (gi = 0; gi < 2; gi++) begin : g_lane
      wire [7:0] lane_w = BASE_VAL + gi;
      assign w_arr[gi] = lane_w;
    end
  endgenerate
  initial begin
    #1;
    $display("%0d %0d", read_top_wire(), w_arr[1]);
  end
endmodule
)";
  frontend::CompileOptions copts;
  const auto compiled = frontend::CompileStringWithDiagnostics("raii_static_init_recovery.sv",
                                                               std::string(kSv), copts);
  EXPECT_TRUE(compiled.diagnostics.HasErrors());
  size_t err_count = 0;
  bool saw_missing_sym = false;
  bool saw_cascading_leak = false;
  for (const auto& d : compiled.diagnostics.Diagnostics()) {
    if (d.severity == DiagnosticSeverity::kError) {
      ++err_count;
      if (d.message.find("missing_symbol_for_recovery_test") != std::string::npos) {
        saw_missing_sym = true;
      }
      if (d.message.find("BASE_VAL") != std::string::npos ||
          d.message.find("lane_w") != std::string::npos ||
          d.message.find("w_plain") != std::string::npos ||
          d.message.find("read_top_wire") != std::string::npos) {
        saw_cascading_leak = true;
      }
    }
  }
  EXPECT_TRUE(saw_missing_sym);
  EXPECT_FALSE(saw_cascading_leak);
  EXPECT_LE(err_count, 2u);
}

TEST(UvmSpecLocalparamCrvTest, NestedConfigDbSpecializationsWideVectorStructVifAndParamClass) {
  constexpr std::string_view kSv = R"(
interface bus_if #(parameter int DW = 16);
  logic [DW-1:0] data;
endinterface

package nested_spec_types_pkg;
  typedef struct packed {
    logic [63:0] hi;
    logic [31:0] mid;
    logic [18:0] lo;
  } pkt115_t;

  class cfg_c #(parameter int DEPTH = 16);
    int depth_val;
    function new(int d = DEPTH);
      depth_val = d;
    endfunction
  endclass

  class rsrc_c #(type T = int);
    T val;
    static function rsrc_c#(T) make(T v);
      rsrc_c#(T) r = new();
      r.val = v;
      return r;
    endfunction
  endclass

  class cfg_db_c #(type T = int);
    static rsrc_c#(T) slot;
    extern static function void set(T v);
    static function T get();
      return slot.val;
    endfunction
  endclass

  function void cfg_db_c::set(T v);
    rsrc_c#(T) r = rsrc_c#(T)::make(v);
    slot = r;
  endfunction

  class holder_c;
    static function void put_local_typedef();
      typedef logic [309:0] wide310_t;
      wide310_t w = 310'h0;
      w[15:0] = 16'hBEEF;
      w[309:306] = 4'hA;
      cfg_db_c#(wide310_t)::set(w);
    endfunction
  endclass
endpackage

module top;
  import nested_spec_types_pkg::*;

  bus_if #(16) u_bus();

  genvar g;
  generate
    for (g = 0; g < 1; g++) begin : g_vif
      initial begin
        u_bus.data = 16'h5A5A;
        cfg_db_c#(virtual bus_if#(16))::set(u_bus);
      end
    end
  endgenerate

  initial begin
    automatic logic [309:0] got_w;
    automatic pkt115_t p_in, p_out;
    automatic cfg_c#(10000) c_in = new(10000);
    automatic cfg_c#(10000) c_out;
    automatic virtual bus_if#(16) got_vif;

    #1;
    holder_c::put_local_typedef();
    got_w = cfg_db_c#(logic [309:0])::get();

    p_in.hi = 64'h1122_3344_5566_7788;
    p_in.mid = 32'hAABB_CCDD;
    p_in.lo = 19'h5_4321;
    cfg_db_c#(pkt115_t)::set(p_in);
    p_out = cfg_db_c#(pkt115_t)::get();

    cfg_db_c#(cfg_c#(10000))::set(c_in);
    c_out = cfg_db_c#(cfg_c#(10000))::get();

    got_vif = cfg_db_c#(virtual bus_if#(16))::get();

    $display("W=%0h,%04h P=%016h,%08h,%05h C=%0d V=%04h",
             got_w[309:306], got_w[15:0],
             p_out.hi, p_out.mid, p_out.lo,
             c_out.depth_val, got_vif.data);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "nested_spec_wide_struct_vif_cls.sv"),
            "W=a,beef P=1122334455667788,aabbccdd,54321 C=10000 V=5a5a\n");
}

TEST(UvmSpecLocalparamCrvTest, ClassAndFunctionLocalparamComplexExpressionsAndArrays) {
  constexpr std::string_view kSv = R"(
package lp_ext_pkg;
  typedef enum logic [1:0] { E_A = 2'd0, E_B = 2'd1, E_C = 2'd2 } kind_e;
  typedef bit [31:0] word32_t;
  typedef struct packed {
    logic [7:0] tag;
    logic [7:0] val;
  } pair_t;

  localparam pair_t P_PAIR = '{tag: 8'h3C, val: 8'hA5};
  localparam int BASE_ARR[2] = '{10, 20};
  localparam int COPY_ARR[2] = BASE_ARR;
  localparam int ENUM_LUT[3] = '{E_A: 100, E_B: 200, E_C: 300};
  localparam string STR_ARR[3] = '{"zero", "one", "two"};

  function automatic int calc_stride(int n);
    int acc = 0;
    for (int i = 0; i < n; i++) acc += (i + 1);
    return acc;
  endfunction

  class base_cfg_c;
    localparam logic [31:0] BASE_MASK = 32'h00AB_CDEF;
    localparam int BASE_P = 12;
  endclass

  class derived_cfg_c #(parameter int W = 8, parameter int D = W * 2) extends base_cfg_c;
    typedef logic [15:0] half_t;
    localparam logic [15:0] CONCAT_V = {8'h12, {2{4'hA}}};
    localparam logic [7:0] MEMBER_V = P_PAIR.tag;
    localparam int ONEHOT_V = $onehot(8'b0001_0000);
    localparam int POPCNT_V = $countones(8'b1010_0110);
    localparam int BITS_V = $bits(half_t);
    localparam int FN_V = calc_stride(4);
    localparam word32_t STR_WORD = "ABCD";
    localparam int DEPTH_V = D;
  endclass

  class slice_user_c;
    static function int read_slice();
      localparam bit [18:0] W = base_cfg_c::BASE_MASK[21:3];
      return int'(W);
    endfunction
  endclass
endpackage

module sub_param #(parameter int P = 1) (output logic [P-1:0] y);
  assign y = '1;
endmodule

module top;
  import lp_ext_pkg::*;
  logic [derived_cfg_c#(8)::BASE_P-1:0] bus_y;
  sub_param #(.P(derived_cfg_c#(8)::BASE_P)) u_sub (.y(bus_y));

  initial begin
    #1;
    $display("SL=%05h C=%04h M=%02h OH=%0d PC=%0d B=%0d FN=%0d D=%0d SW=%08h",
             slice_user_c::read_slice(),
             derived_cfg_c#(8)::CONCAT_V,
             derived_cfg_c#(8)::MEMBER_V,
             derived_cfg_c#(8)::ONEHOT_V,
             derived_cfg_c#(8)::POPCNT_V,
             derived_cfg_c#(8)::BITS_V,
             derived_cfg_c#(8)::FN_V,
             derived_cfg_c#(8)::DEPTH_V,
             derived_cfg_c#(8)::STR_WORD);
    $display("ARR=%0d,%0d,%0d,%s Y=%03h",
             COPY_ARR[1], ENUM_LUT[E_B], ENUM_LUT[E_C], STR_ARR[2], bus_y);
  end
endmodule
)";
  // BASE_MASK = 0x00AB_CDEF -> [21:3] = (0x00AB_CDEF >> 3) & 0x7_FFFF = 0x579BD
  // "ABCD" = 0x41424344; calc_stride(4)=10; bus_y=12'hfff
  EXPECT_EQ(RunSv(kSv, "class_func_localparam_ext.sv"),
            "SL=579bd C=12aa M=3c OH=1 PC=4 B=16 FN=10 D=16 SW=41424344\n"
            "ARR=20,200,300,two Y=fff\n");
}

#ifdef SVPP_HAS_CRAVE
TEST(UvmSpecLocalparamCrvTest, InlineRandomizeTargetStaticFieldsArrayParamsAndScopedReceivers) {
  constexpr std::string_view kSv = R"(
package crv_recv_pkg;
  class cfg_p #(parameter int W = 8);
    localparam int LIMIT = W * 2;
  endclass

  class base_tx;
    rand logic [7:0] base_v;
  endclass

  class my_tx #(parameter int W = 8) extends base_tx;
    static int static_bias = 5;
    localparam int ALLOWED[3] = '{11, 22, 33};
    rand logic [W-1:0] val;
    rand logic [7:0] sel;
  endclass

  typedef my_tx#(8) my_tx8_t;

  my_tx8_t pkg_txns[2];

  class pool_c;
    static my_tx8_t cls_txns[2];
  endclass

  class runner_c;
    my_tx8_t held;
    base_tx as_base;

    function void run_all();
      int ok = 1;
      my_tx8_t td_tx = new();
      held = new();
      as_base = held;
      pool_c::cls_txns[0] = new();
      pkg_txns[0] = new();

      ok &= td_tx.randomize() with {
        val == static_bias + cfg_p#(8)::LIMIT;
        sel inside {ALLOWED};
        sel == ALLOWED[1];
      };
      ok &= get_fwd_tx().randomize() with {
        val == 8'h41;
        sel == 8'h11;
      };
      ok &= my_tx8_t'(as_base).randomize() with {
        val == 8'h42;
        sel == 8'h22;
      };
      ok &= pool_c::cls_txns[0].randomize() with {
        val == 8'h43;
        sel == 8'h33;
      };
      ok &= pkg_txns[0].randomize() with {
        val == 8'h44;
        sel == 8'h44;
      };
      $display("OK=%0d TD=%0d,%0d H=%02h,%02h C=%02h,%02h P=%02h,%02h",
               ok, td_tx.val, td_tx.sel,
               held.val, held.sel,
               pool_c::cls_txns[0].val, pool_c::cls_txns[0].sel,
               pkg_txns[0].val, pkg_txns[0].sel);
    endfunction

    function my_tx#(8) get_fwd_tx();
      return held;
    endfunction
  endclass
endpackage

module top;
  import crv_recv_pkg::*;
  initial begin
    automatic runner_c r = new();
    r.run_all();
  end
endmodule
)";
  // td_tx.val = 5 + 16 = 21, td_tx.sel = 22
  // held randomized twice (fwd then cast) -> final 0x42, 0x22
  EXPECT_EQ(RunSv(kSv, "crv_target_static_and_receivers.sv", /*enable_crv=*/true),
            "OK=1 TD=21,22 H=42,22 C=43,33 P=44,44\n");
}

TEST(UvmSpecLocalparamCrvTest, ConstraintMultiDimForeachAndSolveBeforeThisSuper) {
  constexpr std::string_view kSv = R"(
package crv_foreach_solve_pkg;
  class base_c;
    rand logic [3:0] s;
  endclass

  class mat_c extends base_c;
    rand logic [3:0] a;
    rand logic [3:0] b;
    rand logic [3:0] mat[2][3];

    constraint c_order {
      solve super.s before this.a;
      solve this.a before this.b;
      s == 4'd2;
      a == s + 4'd1;
      b == a + 4'd1;
    }

    constraint c_mat {
      foreach (mat[i, j]) {
        mat[i][j] == (i * 3 + j + 1);
      }
    }
  endclass
endpackage

module top;
  import crv_foreach_solve_pkg::*;
  initial begin
    automatic mat_c m = new();
    automatic int ok = m.randomize();
    $display("OK=%0d S=%0d A=%0d B=%0d M=%0d,%0d,%0d,%0d,%0d,%0d",
             ok, m.s, m.a, m.b,
             m.mat[0][0], m.mat[0][1], m.mat[0][2],
             m.mat[1][0], m.mat[1][1], m.mat[1][2]);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "crv_multidim_foreach_solve.sv", /*enable_crv=*/true),
            "OK=1 S=2 A=3 B=4 M=1,2,3,4,5,6\n");
}

TEST(UvmSpecLocalparamCrvTest, ConstraintChainedPurePackageFunctionsAndLutMux) {
  constexpr std::string_view kSv = R"(
package crv_lut_sub_pkg;
  localparam int LUT_BIAS = 3;
endpackage

package crv_chain_pkg;
  typedef logic [7:0] byte_t;
  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } nib_pair_t;

  localparam logic [7:0] LUT[4] = '{8'h10, 8'h20, 8'h30, 8'h40};

  class util_c;
    extern static function logic [7:0] cls_step(logic [7:0] x);
  endclass

  function logic [7:0] util_c::cls_step(logic [7:0] x);
    cls_step = x + 8'd1;
  endfunction

  function logic [7:0] leaf_map(logic [7:0] v);
    import crv_lut_sub_pkg::*;
    typedef logic [3:0] nib_t;
    logic [7:0] base;
    case (v[1:0]) inside
      [2'd0:2'd1]: base = LUT[v[1:0]];
      default: base = LUT[v[1:0]] + LUT_BIAS;
    endcase
    return base + $bits(nib_t);
  endfunction

  function logic [7:0] mid_fold(logic [7:0] v);
    nib_pair_t np;
    logic [7:0] acc;
    acc = 8'd0;
    np.hi = v[7:4];
    np.lo = v[3:0];
    for (int i = 0; i < $clog2(8); i++) begin
      acc = acc + {4'd0, np.lo};
    end
    return leaf_map(v) + acc;
  endfunction

  function logic [7:0] top_chain(logic [7:0] v);
    return util_c::cls_step(mid_fold(v));
  endfunction

  class item_c;
    rand logic [7:0] in_v;
    rand logic [7:0] out_v;
    constraint c_chain {
      in_v == 8'h12;
      out_v == crv_chain_pkg::top_chain(in_v);
    }
  endclass
endpackage

module top;
  import crv_chain_pkg::*;
  initial begin
    automatic item_c it = new();
    automatic int ok = it.randomize();
    $display("OK=%0d IN=%02h OUT=%02h", ok, it.in_v, it.out_v);
  end
endmodule
)";
  // in_v = 0x12 -> v[1:0]=2 -> default -> LUT[2](0x30) + LUT_BIAS(3) + $bits(nib_t)(4) = 0x37
  // np.lo = 2, $clog2(8) = 3 -> acc = 6 -> mid_fold = 0x37 + 6 = 0x3D
  // util_c::cls_step(0x3D) = 0x3E
  EXPECT_EQ(RunSv(kSv, "crv_chained_pure_pkg_fn.sv", /*enable_crv=*/true), "OK=1 IN=12 OUT=3e\n");
}
#endif

TEST(UvmSpecLocalparamCrvTest, EnumKeyedAssocArrayLocalLiteralWithDefault) {
  constexpr std::string_view kSv = R"(
package aa_lit_pkg;
  typedef enum logic [1:0] { E0 = 2'd0, E1 = 2'd1, E2 = 2'd2, E3 = 2'd3 } mode_e;
  localparam int LP_KEY = 42;
endpackage

module top;
  import aa_lit_pkg::*;
  initial begin
    automatic string names[mode_e] = '{E0: "zero", E1: "one", default: "other"};
    automatic int codes[int] = '{LP_KEY: 100, 8'h07: 200, default: -1};
    $display("N=%s,%s,%s EX=%0d,%0d C=%0d,%0d,%0d",
             names[E0], names[E1], names[E2],
             names.exists(E0), names.exists(E3),
             codes[42], codes[7], codes[99]);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "enum_keyed_assoc_lit.sv"), "N=zero,one,other EX=1,0 C=100,200,-1\n");
}

#ifdef SVPP_HAS_CRAVE
TEST(UvmSpecLocalparamCrvTest, NestedSubObjectMultiDimBoundsAndLutOobSafety) {
  constexpr std::string_view kSv = R"(
package crv_bounds_pkg;
  localparam int SMALL_LUT[4] = '{10, 20, 30, 40};

  class sub_mat_c;
    rand logic [3:0] mat[2][2];
    constraint c_sub {
      foreach (mat[i, j]) {
        mat[i][j] == (i * 2 + j + 1);
      }
    }
  endclass

  class host_c;
    rand sub_mat_c sub;
    rand logic [7:0] asc[1:4];
    rand logic [7:0] desc[3:0];
    rand logic [2:0] oob_idx;
    rand logic [7:0] oob_val;

    function new();
      sub = new();
    endfunction

    constraint c_bounds {
      foreach (asc[i]) asc[i] == i * 10;
      foreach (desc[k]) desc[k] == k + 5;
      oob_idx == 3'd6;
      oob_val == SMALL_LUT[oob_idx];
    }
  endclass
endpackage

module top;
  import crv_bounds_pkg::*;
  initial begin
    automatic host_c h = new();
    automatic int ok = h.randomize();
    $display("OK=%0d SUB=%0d,%0d,%0d,%0d ASC=%0d,%0d,%0d,%0d DESC=%0d,%0d,%0d,%0d OOB=%0d",
             ok,
             h.sub.mat[0][0], h.sub.mat[0][1], h.sub.mat[1][0], h.sub.mat[1][1],
             h.asc[1], h.asc[2], h.asc[3], h.asc[4],
             h.desc[3], h.desc[2], h.desc[1], h.desc[0],
             h.oob_val);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "crv_nested_multidim_bounds_oob.sv", /*enable_crv=*/true),
            "OK=1 SUB=1,2,3,4 ASC=10,20,30,40 DESC=8,7,6,5 OOB=0\n");
}
#endif

}  // namespace
