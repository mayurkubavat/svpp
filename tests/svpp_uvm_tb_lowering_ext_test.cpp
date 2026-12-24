// =============================================================================
// svpp_uvm_tb_lowering_ext_test.cpp — Adversarial Frontend Lowering Regressions
// Covers cross-class localparams, wide/sliced imported localparams, class
// unpacked-array localparam foreach, and extending typedefs of parameterized
// classes.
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

TEST(UvmTbLoweringTest, CrossClassLocalparamFixpointAndInheritance) {
  constexpr std::string_view kSv = R"(
package ext_cfg_pkg;
  class ext_cfg;
    localparam int BASE_SZ = 128;
  endclass
endpackage

package policy_pkg;
  class policy_cfg;
    localparam int WIN_MASK = mid_cfg::MID_LINE - 1;
    localparam int EXT_HALF = ext_cfg_pkg::ext_cfg::BASE_SZ / 2;
    localparam int BOX_VAL  = box_cfg#(16)::DOUBLED + 1;
  endclass

  class mid_cfg;
    localparam int MID_LINE = derived_helper::END_LINE + 4;
  endclass

  class helper_cfg;
    localparam int END_LINE = 64;
  endclass

  class derived_helper extends helper_cfg;
  endclass

  class box_cfg #(int N = 4);
    localparam int DOUBLED = N * 2;
  endclass
endpackage

module top;
  import policy_pkg::*;
  initial begin
    $display("MASK=%0d HALF=%0d BOX=%0d",
             policy_cfg::WIN_MASK, policy_cfg::EXT_HALF, policy_cfg::BOX_VAL);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("cross_cls_lparam.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "MASK=67 HALF=64 BOX=33\n");
}

TEST(UvmTbLoweringTest, ClassLocalparamBitSliceWideImportedParam) {
  constexpr std::string_view kSv = R"(
package addr_pkg;
  localparam logic [47:0] NODE_DMA_END = 48'h0000_0001_0000;
  localparam logic [47:0] WIDE_ADDR    = 48'h0002_0000_0040;
  localparam logic [15:8] OFF_VEC      = 8'hA5;
endpackage

package policy_pkg;
  class addr_policy;
    import addr_pkg::*;
    localparam int HI = 31;
    localparam int LO = 6;
    localparam int DMA_LINE   = (NODE_DMA_END[HI:0] >> LO) - 2;
    localparam logic [47:0] WIDE_SH = WIDE_ADDR >> 6;
    localparam int UPPER16    = WIDE_ADDR[47:32];
    localparam int PLUS16     = WIDE_ADDR[32 +: 16];
    localparam int MINUS16    = WIDE_ADDR[47 -: 16];
    localparam int BIT33      = WIDE_ADDR[33];
    localparam int BIT6       = WIDE_ADDR[6];
    localparam int BIT5       = WIDE_ADDR[5];
    localparam int OFF_HI     = OFF_VEC[15:12];
    localparam int OFF_LO     = OFF_VEC[11:8];
    localparam int OFF_B15    = OFF_VEC[15];
    localparam int NEG        = -16;
    localparam int ASH        = NEG >>> 2;
    localparam int ASH_BIG    = NEG >>> 64;
    localparam int SHR_BIG    = WIDE_ADDR >> 64;
    localparam int XNOR_V     = (8'h0F ~^ 8'h0F) & 8'hFF;

    function int get_dma_line();
      return DMA_LINE;
    endfunction
  endclass
endpackage

module top;
  import policy_pkg::*;
  // Deliberate conflicting module params in scopes_[0] to verify package-class isolation.
  localparam int HI = 7;
  localparam logic [47:0] NODE_DMA_END = 48'h0000_0000_DEAD;

  initial begin
    addr_policy p;
    p = new();
    $display("DMA=%0d WSH=%0h U=%0d P=%0d M=%0d B=%0d%0d%0d",
             p.get_dma_line(), addr_policy::WIDE_SH, addr_policy::UPPER16,
             addr_policy::PLUS16, addr_policy::MINUS16,
             addr_policy::BIT33, addr_policy::BIT6, addr_policy::BIT5);
    $display("OFF=%0h_%0h_%0d ASH=%0d_%0d SHR0=%0d XN=%0h",
             addr_policy::OFF_HI, addr_policy::OFF_LO, addr_policy::OFF_B15,
             addr_policy::ASH, addr_policy::ASH_BIG, addr_policy::SHR_BIG,
             addr_policy::XNOR_V);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("cls_lparam_slice.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text,
            "DMA=1022 WSH=8000001 U=2 P=2 M=2 B=110\n"
            "OFF=a_5_1 ASH=-4_-1 SHR0=0 XN=ff\n");
}

TEST(UvmTbLoweringTest, ClassUnpackedArrayLocalparamForeach) {
  constexpr std::string_view kSv = R"(
class order_tbl_c;
  localparam int NUM_DIR = 4;
  localparam int AWAKE_ORDER [NUM_DIR] = '{2, 0, 3, 1};
  localparam int DESC_TBL [3:0] = '{10, 20, 30, 40};
  localparam int KEYED_TBL [1:4] = '{2: 50, 4: 90, default: 5};
  localparam int REP_TBL [NUM_DIR] = '{4{7}};

  function int sum_order();
    int s = 0;
    foreach (AWAKE_ORDER[k]) begin
      s += AWAKE_ORDER[k] * (k + 1);
    end
    return s;
  endfunction

  function int check_desc();
    int acc = 0;
    int order_chk = 0;
    foreach (DESC_TBL[i]) begin
      acc += DESC_TBL[i] * i;
      order_chk = order_chk * 10 + i;
    end
    // i iterates 3, 2, 1, 0 -> order_chk = 3210; acc = 10*3 + 20*2 + 30*1 + 40*0 = 100
    return acc * 10000 + order_chk;
  endfunction

  function int check_keyed_and_rep();
    int ks = 0;
    int rs = 0;
    foreach (KEYED_TBL[i]) begin
      ks += KEYED_TBL[i];
    end
    foreach (REP_TBL[i]) begin
      rs += REP_TBL[i];
    end
    return ks * 100 + rs;
  endfunction

  function int query_dims();
    return $size(AWAKE_ORDER) * 100 + $left(DESC_TBL) * 10 + $right(DESC_TBL);
  endfunction
endclass

class reader_c;
  function int sum_other();
    int s = 0;
    foreach (order_tbl_c::AWAKE_ORDER[k]) begin
      s += order_tbl_c::AWAKE_ORDER[k];
    end
    return s;
  endfunction
endclass

module top;
  initial begin
    automatic order_tbl_c o = new();
    automatic reader_c r = new();
    $display("ORD=%0d DESC=%0d KR=%0d Q=%0d OTHER=%0d",
             o.sum_order(), o.check_desc(), o.check_keyed_and_rep(),
             o.query_dims(), r.sum_other());
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("cls_arr_foreach.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "ORD=15 DESC=1003210 KR=15028 Q=430 OTHER=6\n");
}

TEST(UvmTbLoweringTest, ClassUnpackedArrayLocalparamForeachTooManyDimsRejected) {
  constexpr std::string_view kSv = R"(
class bad_tbl_c;
  localparam int TBL [4] = '{1, 2, 3, 4};
  function int run();
    int s = 0;
    foreach (TBL[i, j]) begin
      s += i + j;
    end
    return s;
  endfunction
endclass

module top;
  initial begin
    bad_tbl_c b = new();
    $display("%0d", b.run());
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("cls_arr_foreach_bad.sv", std::string(kSv));
  EXPECT_TRUE(compiled.diagnostics.HasErrors());
}

TEST(UvmTbLoweringTest, ClassExtendsTypedefOfParameterizedClass) {
  constexpr std::string_view kSv = R"(
package base_pkg;
  class root_seq;
    string seq_name;
    function new(string name = "root");
      seq_name = name;
    endfunction
  endclass

  class cfg_t;
    int id = 11;
  endclass

  class reg_t;
    int offset = 22;
  endclass

  class base_seq #(type C = int, type R = int) extends root_seq;
    C cfg;
    R regs;
    function new(string name = "base_seq");
      super.new(name);
      cfg = new();
      regs = new();
    endfunction
    virtual function int get_tag();
      return cfg.id + regs.offset;
    endfunction
  endclass

  typedef base_seq#(cfg_t, reg_t) base_cfg_seq_t;
  typedef base_cfg_seq_t          chained_seq_t;

  class same_pkg_seq extends base_cfg_seq_t;
    function new(string name = "same_pkg_seq");
      super.new(name);
    endfunction
    virtual function int get_tag();
      return super.get_tag() + 100;
    endfunction
  endclass

  class chain_pkg_seq extends chained_seq_t;
    function new(string name = "chain_pkg_seq");
      super.new(name);
    endfunction
  endclass

  interface class if_base #(type T = int);
    pure virtual function T get_val();
  endclass
  typedef if_base#(int) int_if_t;

  class impl_c implements int_if_t;
    virtual function int get_val();
      return 77;
    endfunction
  endclass
endpackage

package user_pkg;
  import base_pkg::*;

  class imp_seq extends base_cfg_seq_t;
    function new(string name = "imp_seq");
      super.new(name);
    endfunction
    function int sum_fields();
      return cfg.id * 10 + regs.offset;
    endfunction
  endclass
endpackage

package qual_pkg;
  class qual_seq extends base_pkg::base_cfg_seq_t;
    function new(string name = "qual_seq");
      super.new(name);
    endfunction
  endclass
endpackage

class unit_item_t;
  int code = 5;
endclass

class unit_box #(type T = int, int SCALE = 1);
  T item;
  function new();
    item = new();
  endfunction
  function int scaled();
    return item.code * SCALE;
  endfunction
endclass

typedef unit_box#(unit_item_t, 8) unit_box_t;

class unit_sub extends unit_box_t;
  function new();
    super.new();
  endfunction
endclass

module sub_mod #(parameter int W = 12) (output int out_v);
  class val_base #(int N = 1);
    function int get_n();
      return N;
    endfunction
  endclass
  typedef val_base#(W) mod_base_t;
  class mod_sub extends mod_base_t;
  endclass
  initial begin
    automatic mod_sub ms = new();
    out_v = ms.get_n();
  end
endmodule

module top;
  import base_pkg::*;
  import user_pkg::*;
  import qual_pkg::*;

  int mv;
  sub_mod #(19) u_sub(.out_v(mv));

  initial begin
    automatic same_pkg_seq s1 = new("s1");
    automatic chain_pkg_seq s2 = new("s2");
    automatic imp_seq s3 = new("s3");
    automatic qual_seq s4 = new("s4");
    automatic base_cfg_seq_t poly = s1;
    automatic unit_sub us = new();
    automatic impl_c ic = new();
    automatic int_if_t ih = ic;
    #1;
    $display("S1=%0d:%s S2=%0d S3=%0d S4=%0d POLY=%0d US=%0d IF=%0d MV=%0d",
             s1.get_tag(), s1.seq_name, s2.get_tag(), s3.sum_fields(),
             s4.get_tag(), poly.get_tag(), us.scaled(), ih.get_val(), mv);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("cls_extends_typedef.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "S1=133:s1 S2=33 S3=132 S4=33 POLY=133 US=40 IF=77 MV=19\n");
}

TEST(UvmTbLoweringTest, ClassParamAndLocalparamWidthSignednessCoercion) {
  constexpr std::string_view kSv = R"(
class param_coerce_c #(
  logic [63:0] PBASE = 1,
  logic signed [7:0] PNEG = 8'h80,
  logic [3:0] PLOW = 16'h1234
);
  localparam logic [63:0] BASE = 1;
  localparam logic [63:0] SH   = BASE << 40;
  localparam logic [63:0] PSH  = PBASE << 40;
  localparam logic signed [7:0] NEG = 8'h80;
  localparam int R   = NEG >>> 1;
  localparam int PR  = PNEG >>> 1;
  localparam logic [3:0] LOW = 16'h1234;
  localparam int N1  = -1;
  localparam logic [3:0] OOB = N1[35:32];
  localparam logic OOB_BIT   = N1[32];
  localparam logic [31:0] MIX = 8'sh80 & 32'h0000_FFFF;
  localparam logic [63:0] UDIV = 64'hFFFF_FFFF_FFFF_FFFF / 64'd2;
endclass

module top;
  typedef param_coerce_c#(1) spec_c;
  initial begin
    $display("SH=%016h PSH=%016h R=%0d PR=%0d LOW=%0h PLOW=%0h",
             spec_c::SH, spec_c::PSH, spec_c::R, spec_c::PR, spec_c::LOW, spec_c::PLOW);
    $display("OOB=%0h BIT=%0b MIX=%08h UDIV=%016h",
             spec_c::OOB, spec_c::OOB_BIT, spec_c::MIX, spec_c::UDIV);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("cls_param_coerce.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text,
            "SH=0000010000000000 PSH=0000010000000000 R=-64 PR=-64 LOW=4 PLOW=4\n"
            "OOB=0 BIT=0 MIX=00000080 UDIV=7fffffffffffffff\n");
}

TEST(UvmTbLoweringTest, ClassConstArrayQueryScopedPackedAndShadowing) {
  constexpr std::string_view kSv = R"(
package outer_tbl_pkg;
  localparam int TBL [9] = '{1, 2, 3, 4, 5, 6, 7, 8, 9};
endpackage

localparam int UNIT_TBL [11] = '{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};

class OtherClass;
  localparam logic [7:0] ARR [5] = '{8'h11, 8'h22, 8'h33, 8'h44, 8'h55};
endclass

package query_pkg;
  import outer_tbl_pkg::*;

  class QueryClass;
    localparam logic [7:0] ClassPackedArr [4] = '{8'h01, 8'h02, 8'h03, 8'h04};
    localparam int TBL [3] = '{10, 20, 30};
    localparam int UNIT_TBL [2] = '{7, 8};

    function void report();
      $display("OTH=%0d,%0d,%0d PKD=%0d,%0d,%0d SHD=%0d,%0d",
               $size(OtherClass::ARR), $dimensions(OtherClass::ARR), $size(OtherClass::ARR, 2),
               $dimensions(ClassPackedArr), $size(ClassPackedArr, 1), $size(ClassPackedArr, 2),
               $size(TBL), $size(UNIT_TBL));
    endfunction
  endclass
endpackage

module top;
  import query_pkg::*;
  initial begin
    automatic QueryClass qc = new();
    qc.report();
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("cls_arr_query_ext.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "OTH=5,2,8 PKD=2,4,8 SHD=3,2\n");
}

TEST(UvmTbLoweringTest, OnDemandBaseTypedefAndCrossPkgInterfaceTypedef) {
  constexpr std::string_view kSv = R"(
package ifc_pkg;
  localparam int W = 8;
  interface class Ifc #(type T = int);
    pure virtual function T get_val();
  endclass
  typedef Ifc#(logic [W-1:0]) ifc8_t;
endpackage

package dep_pkg;
  class Base #(int N = 4);
    localparam int DOUBLED = N * 2;
    function int get_n();
      return N;
    endfunction
  endclass

  typedef dep_pkg::Base#(Cfg::W) base_w_t;

  class Derived extends base_w_t;
    localparam int PLUS1 = DOUBLED + 1;
    function int get_plus1();
      return PLUS1;
    endfunction
  endclass

  class Cfg;
    localparam int W = 12;
  endclass
endpackage

module top;
  import dep_pkg::*;
  localparam int W = 4;  // Conflicting module W must not hijack ifc_pkg::W.

  class Impl implements ifc_pkg::ifc8_t;
    virtual function logic [7:0] get_val();
      return 8'hA5;
    endfunction
  endclass

  initial begin
    automatic Derived d = new();
    automatic Impl im = new();
    automatic ifc_pkg::ifc8_t ih = im;
    $display("N=%0d P1=%0d IF=%02h", d.get_n(), d.get_plus1(), ih.get_val());
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("ondemand_base_and_ifc.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "N=12 P1=25 IF=a5\n");

  // Negative check: mismatched width (4-bit instead of ifc_pkg::W=8) must be rejected.
  constexpr std::string_view kBadIfcSv = R"(
package ifc_pkg2;
  localparam int W = 8;
  interface class Ifc #(type T = int);
    pure virtual function T get_val();
  endclass
  typedef Ifc#(logic [W-1:0]) ifc8_t;
endpackage

module top;
  localparam int W = 4;
  class BadImpl implements ifc_pkg2::ifc8_t;
    virtual function logic [3:0] get_val();
      return 4'h5;
    endfunction
  endclass
endmodule
)";
  auto bad_compiled =
      frontend::CompileStringWithDiagnostics("ondemand_ifc_mismatch.sv", std::string(kBadIfcSv));
  EXPECT_TRUE(bad_compiled.diagnostics.HasErrors());
}

TEST(UvmTbLoweringTest, UnimportedPackageTypedefNotLeakedIntoExtends) {
  constexpr std::string_view kSv = R"(
package hidden_base_pkg;
  class secret_base #(int V = 7);
    function int get_v();
      return V;
    endfunction
  endclass
  typedef secret_base#(42) secret_base_t;
endpackage

package isolated_pkg;
  // Does NOT import hidden_base_pkg (IEEE 1800-2023 §26.3).
  class bad_derived extends secret_base_t;
    function int leak_check();
      return get_v();
    endfunction
  endclass
endpackage

module top;
  import isolated_pkg::*;
  initial begin
    automatic bad_derived b = new();
    $display("%0d", b.leak_check());
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("unimported_td_leak.sv", std::string(kSv));
  EXPECT_TRUE(compiled.diagnostics.HasErrors());
}

TEST(UvmTbLoweringTest, DependentWidthAndCrossPkgClassParamOverrideCoercion) {
  constexpr std::string_view kSv = R"(
package dep_w_pkg_a;
  localparam int PW = 8;
  class mask_box #(int W = 8, logic [W-1:0] MASK = 0);
    function int get_mask();
      return int'(MASK);
    endfunction
  endclass
  class pkg_w_box #(logic [PW-1:0] VAL = 0);
    function int get_val();
      return int'(VAL);
    endfunction
  endclass
endpackage

package dep_w_pkg_b;
  localparam int PW = 4;
  localparam int W = 12;
  class caller_cls;
    dep_w_pkg_a::mask_box#(4, 16'hFFFF) pos_box;
    dep_w_pkg_a::mask_box#(.MASK(16'hFFFF), .W(4)) named_box;
    dep_w_pkg_a::pkg_w_box#(16'hFFFF) pkg_box;
    function new();
      pos_box = new();
      named_box = new();
      pkg_box = new();
    endfunction
    function void report();
      $display("POS=%0h NAMED=%0h PKG=%0h", pos_box.get_mask(), named_box.get_mask(),
               pkg_box.get_val());
    endfunction
  endclass
endpackage

module top;
  import dep_w_pkg_b::*;
  initial begin
    automatic caller_cls c = new();
    c.report();
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("dep_width_cross_pkg_override.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());
  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "POS=f NAMED=f PKG=ff\n");
}

TEST(UvmTbLoweringTest, EvalStaticRealRejectsNonRealStringAndArrayShadowing) {
  constexpr std::pair<const char*, std::string_view> kCases[] = {
      {"real_local_str_shadow.sv", R"(
module top;
  localparam real P = 3.5;
  function automatic int f();
    localparam string P = "not_a_real";
    localparam real Q = P + 1.0;
    logic [7:0] x = 8'hFF; return x[0 +: int'(Q)];
  endfunction
  initial $display("%0d", f());
endmodule)"},
      {"real_class_arr_shadow.sv", R"(
package real_shadow_outer_pkg; localparam real P = 3.5; endpackage
module top;
  import real_shadow_outer_pkg::*;
  class holder_c; localparam int P[2] = '{1, 2}; localparam real Q = P + 1.0; endclass
  initial $display("%0d", int'(holder_c::Q * 10.0));
endmodule)"},
      {"real_local_imp_str_shadow.sv", R"(
package str_imp_pkg; localparam string P = "text"; endpackage
module top;
  localparam real P = 3.5;
  function automatic int f();
    import str_imp_pkg::*;
    localparam real Q = P + 1.0;
    logic [7:0] x = 8'hFF; return x[0 +: int'(Q)];
  endfunction
  initial $display("%0d", f());
endmodule)"},
      {"real_unit_mod_arr_shadow.sv", R"(
localparam real P = 3.5;
module top;
  localparam int P[2] = '{1, 2};
  function automatic int f();
    localparam real Q = P + 1.0;
    logic [7:0] x = 8'hFF; return x[0 +: int'(Q)];
  endfunction
  initial $display("%0d", f());
endmodule)"},
  };
  for (const auto& [name, sv] : kCases) {
    EXPECT_TRUE(
        frontend::CompileStringWithDiagnostics(name, std::string(sv)).diagnostics.HasErrors())
        << name;
  }
}

#ifdef SVPP_HAS_CRAVE
TEST(UvmTbLoweringTest, InlineRandomizeLocalVarLocalImportAndInsideLocalPrefix) {
  constexpr std::string_view kSv = R"(
package crv_prec_pkg;
  localparam int M = 13;
  localparam int ALLOWED[2] = '{8'h41, 8'h42};
endpackage
module top;
  localparam int K = 99;
  localparam int M = 88;
  localparam int ALLOWED[2] = '{8'h01, 8'h02};
  localparam int SCAL_OR_ARR[2] = '{8'h01, 8'h02};
  class pkt_c;
    rand logic [7:0] a, b, opc, sc, tag;
    rand int j;
  endclass
  class drv_c;
    localparam int M = 77;
    localparam int ALLOWED[2] = '{8'h03, 8'h04};
    localparam int SCAL_OR_ARR = 8'h77;
    logic [7:0] lut[2];
    function void run();
      import crv_prec_pkg::*;
      pkt_c tx = new();
      int K = 7, ok = 1;
      logic [7:0] tags[3];
      lut[0] = 8'h55;
      lut[1] = 8'hAA;
      for (int j = 0; j < 3; j++) begin
        ok &= tx.randomize() with {
          j == 0;
          a == K;
          b == M;
          opc inside {ALLOWED};
          sc inside {SCAL_OR_ARR};
          tag == lut[local::j inside {1, 2}];
        };
        tags[j] = tx.tag;
        if (tx.a != 8'd7 || tx.b != 8'd13 || tx.sc != 8'h77 || !(tx.opc inside {8'h41, 8'h42}))
          ok = 0;
      end
      $display("OK=%0d T=%02h,%02h,%02h", ok, tags[0], tags[1], tags[2]);
    endfunction
  endclass
  initial begin automatic drv_c d = new(); d.run(); end
endmodule
)";
  frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  auto compiled = frontend::CompileStringWithDiagnostics("crv_prec_and_inside_local.sv",
                                                         std::string(kSv), copts);
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());
  sim::Kernel kernel(*compiled.design);
  auto solver = crave_adapter::CreateCraveSolver();
  kernel.SetConstraintSolver(solver.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "OK=1 T=55,aa,aa\n");
}
#endif

}  // namespace
