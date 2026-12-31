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

TEST(UvmTbLoweringTest, BareDefaultParamClassCanonicalCastAndConfigDb) {
  constexpr std::string_view kSv = R"(
package cfg_pkg_a;
  class P #(int W = 8);
    int val = W;
  endclass
endpackage

package cfg_pkg_b;
  class P #(int W = 16);
    int val = W;
  endclass
endpackage

class Item #(int W = 8);
  static int cnt = 0;
  bit [W-1:0] data;
  function new(bit [W-1:0] d = '0);
    data = d;
    cnt = cnt + 1;
  endfunction
  virtual function int get_v();
    return int'(data);
  endfunction
endclass

class ChildItem extends Item;
  int extra;
  function new(bit [7:0] d = 8'd0, int e = 0);
    super.new(d);
    extra = e;
  endfunction
  virtual function int get_v();
    return super.get_v() + extra;
  endfunction
endclass

class Box #(type T = Item);
  T obj;
  function new(T o = null);
    obj = o;
  endfunction
endclass

class CfgDb #(type T = int);
  static T pool[string];
  static function void set(string key, T val);
    pool[key] = val;
  endfunction
  static function bit get(string key, output T val);
    if (!pool.exists(key)) return 0;
    val = pool[key];
    return 1;
  endfunction
endclass

module top;
  initial begin
    automatic Item a = new(8'd11);
    automatic Item#() b = new(8'd22);
    automatic Item#(8) c = new(8'd33);
    automatic Item#(16) d16 = new(16'd444);
    automatic ChildItem ch = new(8'd5, 100);
    automatic Box bx_bare = new(a);
    automatic cfg_pkg_a::P pa1 = new();
    automatic cfg_pkg_b::P pb1 = new();
    Item h_bare;
    Item#() h_empty;
    Item#(8) h_expl;
    Item#(16) h_16;
    ChildItem ch_out;
    Box#(Item#(8)) bx_expl;
    cfg_pkg_a::P#(8) pa2;
    cfg_pkg_b::P#(16) pb2;
    automatic int ok_cast = 0;
    automatic int ok_fail = 0;
    automatic int ok_db = 0;
    automatic int ok_box = 0;
    automatic int ok_pkg = 0;

    // Bare, empty-#(), and explicit-default share ClassId for $cast and Child upcast/downcast.
    ok_cast += $cast(h_expl, a);
    ok_cast += $cast(h_bare, c);
    ok_cast += $cast(h_empty, c);
    ok_cast += $cast(h_expl, ch);
    ok_cast += $cast(ch_out, h_expl);
    // Distinct specialization must fail $cast.
    ok_fail = $cast(h_16, a) ? 1 : 0;

    // Typed constructors across bare and explicit-default.
    h_bare = Item#(8)::new(8'd77);
    h_expl = Item::new(8'd88);

    // Config-DB canonicalization across bare, #(), and #(8); distinct from #(16).
    CfgDb#(Item)::set("k", ch);
    ok_db += CfgDb#(Item#())::get("k", h_empty);
    ok_db += CfgDb#(Item#(8))::get("k", h_expl);
    ok_db += (!CfgDb#(Item#(16))::get("k", h_16)) ? 1 : 0;

    // Nested default-parameterized class canonicalization (`Box` == `Box#()` == `Box#(Item#(8))`).
    ok_box = $cast(bx_expl, bx_bare);

    // Colliding package parameterized classes remain isolated per package.
    ok_pkg = $cast(pa2, pa1) + $cast(pb2, pb1) + ($cast(pa2, pb1) ? 10 : 0);

    // Item#(8)::cnt should be 6 (a, b, c, ch, h_bare, h_expl); Item#(16)::cnt should be 1 (d16).
    $display("CAST=%0d:%0d DB=%0d:%0d:%0d CNT=%0d:%0d:%0d:%0d BOX=%0d:%0d PKG=%0d:%0d:%0d",
             ok_cast, ok_fail, ok_db, h_empty.get_v(), h_expl.get_v(),
             Item::cnt, Item#(8)::cnt, a.cnt, Item#(16)::cnt,
             ok_box, bx_expl.obj.get_v(), ok_pkg, pa2.val, pb2.val);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("bare_def_param_cls_canon.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text,
            "CAST=5:0 DB=3:105:105 CNT=6:6:6:1 BOX=1:11 PKG=2:8:16\n");
}

TEST(UvmTbLoweringTest, BareDefaultParamVirtualInterfaceCanonicalConfigDb) {
  constexpr std::string_view kSv = R"(
interface param_bus_if #(parameter int DATA_W = 8, parameter int TAG_W = 4);
  logic [DATA_W-1:0] data;
  logic [TAG_W-1:0] tag;
endinterface

class VifDb #(type T = int);
  static T pool[string];
  static function void set(string key, T val);
    pool[key] = val;
  endfunction
  static function bit get(string key, output T val);
    if (!pool.exists(key)) return 0;
    val = pool[key];
    return 1;
  endfunction
endclass

class VifDrv #(type VIF = virtual param_bus_if);
  VIF vif;
  function void drive(int d, int t);
    vif.data = d;
    vif.tag = t;
  endfunction
endclass

module top;
  param_bus_if if8();
  param_bus_if #(16, 4) if16();

  initial begin
    virtual param_bus_if v_bare;
    virtual param_bus_if#() v_empty;
    virtual param_bus_if#(8) v_pos;
    virtual param_bus_if#(.DATA_W(8), .TAG_W(4)) v_named;
    virtual param_bus_if#(16, 4) v_16;
    automatic VifDrv d_bare = new();
    VifDrv#(virtual param_bus_if#(8, 4)) d_expl;
    automatic int ok = 0;
    automatic int ok_drv = 0;

    // Set via bare virtual interface, get via #(), #(8), and #(.DATA_W(8), .TAG_W(4)).
    VifDb#(virtual param_bus_if)::set("vif", if8);
    VifDb#(virtual param_bus_if#(16, 4))::set("vif", if16);
    ok += VifDb#(virtual param_bus_if)::get("vif", v_bare);
    ok += VifDb#(virtual param_bus_if#())::get("vif", v_empty);
    ok += VifDb#(virtual param_bus_if#(8))::get("vif", v_pos);
    ok += VifDb#(virtual param_bus_if#(.DATA_W(8), .TAG_W(4)))::get("vif", v_named);
    ok += VifDb#(virtual param_bus_if#(16, 4))::get("vif", v_16);

    v_named.data = 8'hA5;
    v_named.tag = 4'h3;
    v_16.data = 16'h1234;
    v_16.tag = 4'h9;
    #1;

    // Parameterized class with default virtual interface parameter canonicalizes identically.
    ok_drv = $cast(d_expl, d_bare);
    d_expl.vif = v_pos;
    d_expl.drive(8'h5C, 4'h7);
    #1;

    $display("OK=%0d D8=%02h:%0h D16=%04h:%0h DRV=%0d:%02h:%0h",
             ok, v_bare.data, v_empty.tag, v_16.data, v_16.tag, ok_drv, if8.data, if8.tag);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("bare_def_param_vif_canon.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "OK=5 D8=5c:7 D16=1234:9 DRV=1:5c:7\n");
}

TEST(UvmTbLoweringTest, MixinAndParameterizedBaseInheritedFieldsAndMethods) {
  constexpr std::string_view kSv = R"(
package mix_base_pkg;
  class PkgBase #(int W = 4);
    localparam int DOUBLE_W = W * 2;
    typedef logic [W-1:0] word_t;
    word_t payload;
    int tag = 5;
    protected int secret = W + 1;
    function new(int p = 0);
      payload = p;
    endfunction
    virtual function int calc();
      return int'(payload) + tag;
    endfunction
  endclass
endpackage

package mix_user_pkg;
  class PkgMixin #(type BASE = int) extends BASE;
    int bonus;
    function new(int p = 0, int b = 2);
      super.new(p);
      bonus = b;
    endfunction
    virtual function int calc();
      return super.calc() + bonus + secret + DOUBLE_W + $bits(payload);
    endfunction
  endclass
endpackage

class ParamBase #(int W = 4);
  localparam int DOUBLE_W = W * 2;
  typedef logic [W-1:0] word_t;
  word_t payload;
  int tag = 5;
  protected int secret = W + 1;
  function new(int p = 0);
    payload = p;
  endfunction
  virtual function int calc();
    return int'(payload) + tag;
  endfunction
endclass

// Mixin whose default type parameter is a parameterized base class.
class DefParamMixin #(type BASE = ParamBase#(16)) extends BASE;
  int bonus;
  function new(int p = 0, int b = 3);
    super.new(p);
    bonus = b;
  endfunction
  virtual function int calc();
    return super.calc() + bonus + secret + DOUBLE_W + $bits(payload);
  endfunction
endclass

// Mixin with non-class default `int`, specialized with bare default-parameterized `ParamBase` and `ParamBase#(12)`.
class BareBaseMixin #(type BASE = int) extends BASE;
  int extra;
  function new(int p = 0, int e = 1);
    super.new(p);
    extra = e;
  endfunction
  function int inspect();
    return int'(payload) + tag + extra + secret + DOUBLE_W + $bits(payload);
  endfunction
endclass

// Stacked mixin and concrete child extending stacked mixin.
class Layer2Mixin #(type BASE = ParamBase) extends BASE;
  int scale;
  function new(int p = 0, int b = 3, int s = 10);
    super.new(p, b);
    scale = s;
  endfunction
  function int full_score();
    return calc() + scale + int'(payload);
  endfunction
endclass

class ChildOfStacked extends Layer2Mixin#(DefParamMixin#(ParamBase#(16)));
  function new(int p = 0, int b = 3, int s = 10);
    super.new(p, b, s);
  endfunction
endclass

// Dependent parameterized base chain with bare default derived class.
class MidBase #(int K = 6) extends ParamBase#(K * 2);
  int mid_tag = K;
endclass

class LeafFromBareMid extends MidBase;
  function int leaf_info();
    return $bits(payload) * 100 + DOUBLE_W + mid_tag + secret;
  endfunction
endclass

module top;
  initial begin
    automatic DefParamMixin m_def = new(10, 4);
    DefParamMixin#(ParamBase#(16)) m_expl;
    ParamBase#(16) pb16;
    automatic DefParamMixin#(ParamBase#(32)) m32 = new(20, 7);
    automatic BareBaseMixin#(ParamBase) bm_bare = new(3, 2);
    BareBaseMixin#(ParamBase#(4)) bm_expl;
    automatic ChildOfStacked cs = new(10, 4, 10);
    automatic LeafFromBareMid lf = new();
    automatic mix_user_pkg::PkgMixin#(mix_base_pkg::PkgBase#(20)) pm = new(5, 2);
    automatic int ok_m = 0;
    automatic int ok_bm = 0;

    // 1. Bare DefParamMixin (BASE = ParamBase#(16)): 10+5+4+17+32+16 = 84.
    ok_m = $cast(m_expl, m_def) + $cast(pb16, m_def);
    // 2. DefParamMixin#(ParamBase#(32)): 20+5+7+33+64+32 = 161.
    // 3. BareBaseMixin#(ParamBase) == BareBaseMixin#(ParamBase#(4)): 3+5+2+5+8+4 = 27.
    ok_bm = $cast(bm_expl, bm_bare);
    // 4. ChildOfStacked (p=10, b=4, s=10): 84+10+10 = 104.
    // 5. LeafFromBareMid (MidBase#(6) -> ParamBase#(12)): 12*100+24+6+13 = 1243.
    // 6. Cross-package mixin (W=20): 5+5+2+21+40+20 = 93.

    $display("MDEF=%0d:%0d M32=%0d BM=%0d:%0d CS=%0d LF=%0d PM=%0d",
             ok_m, m_expl.calc(), m32.calc(), ok_bm, bm_expl.inspect(),
             cs.full_score(), lf.leaf_info(), pm.calc());
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("mixin_param_base_fields.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "MDEF=2:84 M32=161 BM=1:27 CS=104 LF=1243 PM=93\n");
}

TEST(UvmTbLoweringTest, BareDefaultParamClassStaticInitAndNestedClass) {
  constexpr std::string_view kSv = R"(
class Outer #(int W = 8);
  class Inner;
    int v = 42;
  endclass
  static int s_init = compute();
  static function int compute();
    return W * 3 + 1;
  endfunction
endclass

module top;
  initial begin
    // Only bare `Outer` is referenced (never `Outer#(8)` explicitly); static init must still run!
    automatic Outer o = new();
    automatic Outer::Inner in1 = new();
    automatic Outer#(16)::Inner in2 = new();
    $display("S=%0d:%0d IN=%0d:%0d", o.s_init, Outer::s_init, in1.v, in2.v);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("bare_def_static_init_nested.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "S=25:25 IN=42:42\n");
}

TEST(UvmTbLoweringTest, SelfReferentialDefaultTemplateClassIdentity) {
  constexpr std::string_view kSv = R"(
class Node #(type T = Node);
  T next;
  int id;
  function new(int i = 0);
    id = i;
  endfunction
endclass

module top;
  initial begin
    automatic Node a = new(11);
    automatic Node#() b = new(22);
    automatic Node#(Node) c = new(33);
    automatic Node#(int) di = new(44);
    automatic Node#(Node#(int)) dni = new(55);
    Node t_bare;
    Node#() t_empty;
    Node#(Node) t_self;
    Node#(int) t_int;
    Node#(Node#(int)) t_ni;
    automatic int ok_same = 0;
    automatic int ok_diff = 0;

    ok_same += $cast(t_empty, a);
    ok_same += $cast(t_self, a);
    ok_same += $cast(t_bare, b);
    ok_same += $cast(t_self, b);
    ok_same += $cast(t_bare, c);
    ok_same += $cast(t_empty, c);
    ok_diff += $cast(t_int, a);
    ok_diff += $cast(t_ni, a);
    ok_diff += $cast(t_bare, di);
    ok_diff += $cast(t_bare, dni);

    a.next = c;
    $display("SAME=%0d DIFF=%0d LINK=%0d:%0d", ok_same, ok_diff, a.id, a.next.id);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("self_ref_default_template.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "SAME=6 DIFF=0 LINK=11:33\n");
}

TEST(UvmTbLoweringTest, DependentAndRealStringVifDefaultCanonicalization) {
  constexpr std::string_view kSv = R"(
interface dep_if #(
  localparam int K = 2,
  parameter int W = 8,
  parameter int D = W * K,
  parameter real GAIN = 1.5,
  parameter string MODE = "fast"
);
  logic [D-1:0] bus;
endinterface

interface tp_only_if #(type T = int);
  T val;
endinterface

class VifDb #(type T = int);
  static T pool[string];
  static function void set(string key, T val);
    pool[key] = val;
  endfunction
  static function bit get(string key, output T val);
    if (!pool.exists(key)) return 0;
    val = pool[key];
    return 1;
  endfunction
endclass

module top;
  dep_if if_def();
  dep_if #(16) if_wide();
  dep_if #(8, 16, 2.5, "fast") if_gain();
  dep_if #(8, 16, 1.5, "slow") if_mode();
  tp_only_if if_tp();

  initial begin
    virtual dep_if v_bare;
    virtual dep_if#() v_empty;
    virtual dep_if#(8) v_w;
    virtual dep_if#(8, 16) v_wd;
    virtual dep_if#(8, 16, 1.5, "fast") v_full;
    virtual dep_if#(16) v_wide;
    virtual dep_if#(8, 16, 2.5, "fast") v_gain;
    virtual dep_if#(8, 16, 1.5, "slow") v_mode;
    virtual tp_only_if vt_bare;
    virtual tp_only_if#() vt_empty;
    automatic int ok_def = 0;
    automatic int ok_sep = 0;
    automatic int ok_tp = 0;

    VifDb#(virtual dep_if)::set("k", if_def);
    VifDb#(virtual dep_if#(16))::set("k", if_wide);
    VifDb#(virtual dep_if#(8, 16, 2.5, "fast"))::set("k", if_gain);
    VifDb#(virtual dep_if#(8, 16, 1.5, "slow"))::set("k", if_mode);
    VifDb#(virtual tp_only_if)::set("tp", if_tp);

    ok_def += VifDb#(virtual dep_if)::get("k", v_bare);
    ok_def += VifDb#(virtual dep_if#())::get("k", v_empty);
    ok_def += VifDb#(virtual dep_if#(8))::get("k", v_w);
    ok_def += VifDb#(virtual dep_if#(8, 16))::get("k", v_wd);
    ok_def += VifDb#(virtual dep_if#(8, 16, 1.5, "fast"))::get("k", v_full);

    ok_sep += VifDb#(virtual dep_if#(16))::get("k", v_wide);
    ok_sep += VifDb#(virtual dep_if#(8, 16, 2.5, "fast"))::get("k", v_gain);
    ok_sep += VifDb#(virtual dep_if#(8, 16, 1.5, "slow"))::get("k", v_mode);

    ok_tp += VifDb#(virtual tp_only_if)::get("tp", vt_bare);
    ok_tp += VifDb#(virtual tp_only_if#())::get("tp", vt_empty);

    v_full.bus = 16'hBEEF;
    v_wide.bus = 32'hCAFE_BABE;
    v_gain.bus = 16'h1111;
    v_mode.bus = 16'h2222;
    vt_empty.val = 77;
    #1;

    $display("DEF=%0d SEP=%0d TP=%0d B=%04h:%08h:%04h:%04h:%0d",
             ok_def, ok_sep, ok_tp, v_bare.bus, if_wide.bus, if_gain.bus, if_mode.bus,
             vt_bare.val);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("dep_real_str_vif_canon.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "DEF=5 SEP=3 TP=2 B=beef:cafebabe:1111:2222:77\n");
}

TEST(UvmTbLoweringTest, PackageQualifiedBareBaseNoLeakAndNoBodyTypedefHijack) {
  constexpr std::string_view kSv = R"(
package pkg_b;
  class P #(int W = 12);
    int tag = W;
    function int get_w();
      return W;
    endfunction
  endclass
endpackage

package pkg_a;
  int leaked_init = 0;
  function int record_leak();
    leaked_init = leaked_init + 1;
    return 99;
  endfunction

  // Unreferenced parameterized class with static side-effect; must NOT materialize!
  class P #(int W = 8);
    static int s_bad = record_leak();
    int tag = W;
  endclass

  class Hijack;
    int tag = 77;
  endclass

  class Child extends pkg_b::P;
    typedef Hijack P;
    function int check();
      return tag + get_w();
    endfunction
  endclass
endpackage

module top;
  initial begin
    automatic pkg_a::Child ch = new();
    pkg_b::P#(12) pb;
    automatic int ok = 0;
    ok = $cast(pb, ch);
    $display("OK=%0d VAL=%0d LEAK=%0d", ok, ch.check(), pkg_a::leaked_init);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("pkg_qual_bare_base_no_leak.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "OK=1 VAL=24 LEAK=0\n");
}

TEST(UvmTbLoweringTest, CrossInstanceAndParameterizedNestedClassAliasing) {
  constexpr std::string_view kSv = R"(
module sub #(parameter int ID = 0);
  class Outer #(int W = 8);
    class Inner;
      function int get();
        return ID * 10 + 1;
      endfunction
    endclass
    class PInner #(int N = 4);
      function int get();
        return ID * 10 + N;
      endfunction
    endclass
  endclass

  int r1, r2, r3, r4, ok_cast;
  initial begin
    automatic Outer::Inner a = new();
    automatic Outer#(8)::Inner b = new();
    automatic Outer::PInner c = new();
    automatic Outer#(8)::PInner d = new();
    Outer::PInner#(4) pe;
    r1 = a.get();
    r2 = b.get();
    r3 = c.get();
    r4 = d.get();
    ok_cast = $cast(pe, d);
  end
endmodule

module top;
  sub #(10) u1();
  sub #(20) u2();
  initial begin
    #1;
    $display("U1=%0d:%0d:%0d:%0d:%0d U2=%0d:%0d:%0d:%0d:%0d",
             u1.r1, u1.r2, u1.r3, u1.r4, u1.ok_cast,
             u2.r1, u2.r2, u2.r3, u2.r4, u2.ok_cast);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("cross_inst_nested_alias.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "U1=101:101:104:104:1 U2=201:201:204:204:1\n");
}

TEST(UvmTbLoweringTest, BareDefaultClassStaticAccessInPkgSubprogramAndClassTypedef) {
  constexpr std::string_view kSv = R"(
package s5_pkg;
  class OnlyStatic #(int W = 8);
    static int s_init = compute();
    static function int compute();
      return W * 5 + 3;
    endfunction
  endclass

  class TdTarget #(int K = 7);
    static int s_val = init_v();
    static function int init_v();
      return K * 10 + 2;
    endfunction
  endclass

  class TdHolder;
    typedef TdTarget target_t;
  endclass

  function int read_only_static();
    return OnlyStatic::s_init;
  endfunction
endpackage

module top;
  initial begin
    $display("PKG=%0d TD=%0d", s5_pkg::read_only_static(),
             s5_pkg::TdHolder::target_t::s_val);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("bare_def_pkg_fn_static_td.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "PKG=43 TD=72\n");
}

TEST(UvmTbLoweringTest, ImplementsParameterizedInterfaceWithForwardDerivedConfig) {
  constexpr std::string_view kSv = R"(
typedef class Cfg;

interface class Ifc #(int W = 4);
  pure virtual function int width();
endclass

class Impl implements Ifc#(Cfg::W);
  virtual function int width();
    return Cfg::W;
  endfunction
endclass

class CfgBase;
  localparam int W = 12;
endclass

class Cfg extends CfgBase;
endclass

module top;
  initial begin
    automatic Impl imp = new();
    Ifc#(12) if12;
    Ifc#(4) if4;
    automatic int ok12 = 0;
    automatic int ok4 = 0;
    ok12 = $cast(if12, imp);
    ok4 = $cast(if4, imp);
    $display("OK=%0d:%0d W=%0d", ok12, ok4, if12.width());
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("impl_param_ifc_fwd_cfg.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "OK=1:0 W=12\n");
}

TEST(UvmTbLoweringTest, PackageQualifiedExtendsCoexistsWithExplicitLocalSpecs) {
  constexpr std::string_view kSv = R"(
package pkg_b;
  class P #(int W = 12);
    int tag = W;
  endclass
endpackage

package pkg_a;
  class P #(int W = 8);
    static int s_val = W * 10;
    int tag = W;
  endclass

  class ChildDef extends pkg_b::P;
  endclass

  class Child16 extends pkg_b::P#(16);
  endclass

  P#(16) g_p16;

  function int use_p8();
    automatic P#(8) h = new();
    return h.tag + P#(8)::s_val;
  endfunction

  function int use_p16();
    if (g_p16 == null) g_p16 = new();
    return g_p16.tag + P#(16)::s_val;
  endfunction
endpackage

class UnitP #(int W = 5);
  int v = W;
endclass

class UnitChild extends pkg_b::P;
endclass

UnitP#(5) g_u5;

function int use_u5();
  if (g_u5 == null) g_u5 = new();
  return g_u5.v;
endfunction

module top;
  initial begin
    automatic pkg_a::ChildDef cd = new();
    automatic pkg_a::Child16 c16 = new();
    automatic UnitChild uc = new();
    $display("C=%0d:%0d:%0d P=%0d:%0d U=%0d",
             cd.tag, c16.tag, uc.tag, pkg_a::use_p8(), pkg_a::use_p16(), use_u5());
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("pkg_qual_coexists_explicit_specs.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "C=12:16:12 P=88:176 U=5\n");
}

TEST(UvmTbLoweringTest, BareDefaultParamNestedClassCanonicalization) {
  constexpr std::string_view kSv = R"(
class OuterA;
  class PInner #(int N = 4);
    static int s_init = compute();
    int v = N;
    static function int compute();
      return N * 10 + 1;
    endfunction
  endclass
endclass

class OuterB;
  class PInner #(int N = 6);
    static int s_init = compute();
    int v = N;
    static function int compute();
      return N * 10 + 2;
    endfunction
  endclass
endclass

class Holder;
  typedef OuterB::PInner b_in_t;
  OuterA::PInner fld;
  function new();
    fld = new();
  endfunction
endclass

module top;
  initial begin
    automatic OuterA::PInner a = new();
    automatic Holder h = new();
    OuterA::PInner#(4) a_expl;
    automatic int ok = 0;
    ok = $cast(a_expl, a);
    $display("S=%0d:%0d:%0d CAST=%0d:%0d FLD=%0d",
             OuterA::PInner::s_init, OuterB::PInner::s_init, Holder::b_in_t::s_init,
             ok, a_expl.v, h.fld.v);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("bare_def_nested_canon.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "S=41:62:62 CAST=1:4 FLD=4\n");
}

TEST(UvmTbLoweringTest, ExplicitParamBaseAndImplementsNoDefaultLeakForwardMultiHopCfg) {
  constexpr std::string_view kSv = R"(
typedef class Cfg;
typedef class CfgMid;
typedef class CfgRoot;

int def_base_leak = 0;
function int mark_base_init(int w);
  if (w == 4) def_base_leak = def_base_leak + 1;
  return w * 10;
endfunction

class Base #(int W = 4);
  static int s_tag = mark_base_init(W);
  int bw = W;
endclass

interface class Ifc #(int W = 4);
  pure virtual function int iw();
endclass

class Derived extends Base#(Cfg::W) implements Ifc#(Cfg::W);
  virtual function int iw();
    return bw + Cfg::W;
  endfunction
endclass

class Cfg extends CfgMid;
endclass

class CfgMid extends CfgRoot;
endclass

class CfgRoot;
  localparam int W = 12;
endclass

module top;
  initial begin
    automatic Derived d = new();
    Base#(12) b12;
    Ifc#(12) if12;
    automatic int ok_b = 0;
    automatic int ok_i = 0;
    ok_b = $cast(b12, d);
    ok_i = $cast(if12, d);
    $display("OK=%0d:%0d BW=%0d IW=%0d TAG=%0d LEAK=%0d",
             ok_b, ok_i, b12.bw, if12.iw(), Base#(12)::s_tag, def_base_leak);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("explicit_param_base_no_def_leak.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "OK=1:1 BW=12 IW=24 TAG=120 LEAK=0\n");
}

TEST(UvmTbLoweringTest, ParamOuterQualifiedBareNestedStaticAccessNoSiblingLeak) {
  constexpr std::string_view kSv = R"(
int leak_a = 0;

function int bump_a();
  leak_a = leak_a + 1;
  return 99;
endfunction

class OuterA #(int W = 8);
  class PInner #(int N = 4);
    static int s_init = bump_a();
  endclass
endclass

class OuterB #(int W = 8);
  class PInner #(int N = 7);
    static int s_init = compute();
    static function int compute();
      return N * 10 + 3;
    endfunction
  endclass
endclass

module top;
  initial begin
    $display("B=%0d LEAK=%0d", OuterB#(16)::PInner::s_init, leak_a);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("param_outer_bare_nested_no_leak.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "B=73 LEAK=0\n");
}

TEST(UvmTbLoweringTest, ExplicitParamNestedStaticAccessWithModuleParamAndPkgNoLeak) {
  constexpr std::string_view kSv = R"(
int leak_u = 0;
function int bump_u();
  leak_u = leak_u + 1;
  return 99;
endfunction

class OuterA #(int W = 8);
  class PInner #(int N = 4);
    static int s_init = bump_u();
  endclass
endclass

class OuterB #(int W = 8);
  class PInner #(int N = 4);
    static int s_init = compute();
    static function int compute();
      return N * 10 + 1;
    endfunction
  endclass
endclass

package npkg;
  int leak_p = 0;
  function int bump_p();
    leak_p = leak_p + 1;
    return 99;
  endfunction

  class OuterA #(int W = 8);
    class PInner #(int N = 4);
      static int s_init = bump_p();
    endclass
  endclass

  class OuterB #(int W = 8);
    class PInner #(int N = 4);
      static int s_init = compute();
      static function int compute();
        return N * 10 + 2;
      endfunction
    endclass
  endclass
endpackage

module sub #(parameter int K = 5);
  int r_u, r_p;
  initial begin
    r_u = OuterB#(16)::PInner#(K)::s_init;
    r_p = npkg::OuterB#(16)::PInner#(K)::s_init;
  end
endmodule

module top;
  sub #(9) u();
  initial begin
    #1;
    $display("RU=%0d RP=%0d LU=%0d LP=%0d", u.r_u, u.r_p, leak_u, npkg::leak_p);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics(
      "explicit_param_nested_modparam_pkg_no_leak.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "RU=91 RP=92 LU=0 LP=0\n");
}

TEST(UvmTbLoweringTest, SingleSegmentPackageRefNoLeakAndModuleClassShadow) {
  constexpr std::string_view kSv = R"(
package P;
  int x = 42;
  int pkg_leak = 0;
  function int bump();
    pkg_leak = pkg_leak + 1;
    return 99;
  endfunction

  class P #(int W = 8);
    static int s = bump();
  endclass
endpackage

module shadow_mod;
  class P #(int W = 8);
    static int s = compute();
    static function int compute();
      return W * 4 + 3;
    endfunction
  endclass

  int loc_v;
  initial begin
    loc_v = P::s;
  end
endmodule

module top;
  shadow_mod u();
  initial begin
    #1;
    $display("X=%0d LOC=%0d LEAK=%0d", P::x, u.loc_v, P::pkg_leak);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("single_seg_pkg_ref_and_shadow.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "X=42 LOC=35 LEAK=0\n");
}

TEST(UvmTbLoweringTest, ParameterizedClassScopedTypedefBasicAndPkg) {
  constexpr std::string_view kSv = R"(
package sc_pkg;
  class C #(int W = 8);
    typedef logic [W-1:0] vec_t;
    typedef struct packed {
      logic [W-1:0] hi;
      logic [W-1:0] lo;
    } pkt_t;
    typedef struct {
      logic [W-1:0] data;
      int tag;
    } upkt_t;
    typedef enum logic [W-1:0] { E_A = 1, E_B = 2 } e_t;
    typedef logic [W-1:0] arr_t [4];
  endclass
endpackage

class UnitC #(int W = 8);
  typedef logic [W-1:0] vec_t;
  typedef struct packed {
    logic [W-1:0] hi;
    logic [W-1:0] lo;
  } pkt_t;
  typedef enum logic [W-1:0] { U_A = 1, U_B = 2 } e_t;
  typedef logic [W-1:0] arr_t [4];
endclass

module sub #(parameter int M = 8);
  sc_pkg::C#(M)::vec_t mv;
  int bw;
  int masked;
  initial begin
    mv = 32'hFFFF_FFFF;
    bw = $bits(mv);
    masked = mv;
  end
endmodule

module top;
  sub #(10) u_sub();

  function automatic UnitC#(16)::vec_t mask_fn(UnitC#(16)::vec_t x);
    return x;
  endfunction

  initial begin
    automatic UnitC#(16)::vec_t v16;
    automatic sc_pkg::C#(24)::vec_t v24;
    automatic UnitC#(12)::pkt_t p12;
    automatic sc_pkg::C#(16)::upkt_t u16;
    automatic UnitC#(8)::e_t e8;
    automatic UnitC#(16)::arr_t a16;
    automatic UnitC#(16)::vec_t fn_out;
    automatic UnitC#(12)::vec_t cast_out;
    #1;
    v16 = 32'h0001_ABCD;
    v24 = 32'hFF12_3456;
    p12.hi = 12'hA55;
    p12.lo = 12'h3CC;
    u16.data = 16'hBEEF;
    u16.tag = 42;
    e8 = UnitC#(8)::e_t'(2);
    a16[0] = 16'h1234;
    a16[3] = 16'h5678;
    fn_out = mask_fn(16'hCAFE);
    cast_out = UnitC#(12)::vec_t'(32'h12345);
    $display("V16=%0d:%0h V24=%0d:%0h P12=%0d:%0h:%0h U16=%0h:%0d",
             $bits(v16), v16, $bits(v24), v24, $bits(p12), p12.hi, p12.lo, u16.data, u16.tag);
    $display("E8=%0d:%0d A16=%0d:%0d:%0h:%0h SUB=%0d:%0h FN=%0h CAST=%0h",
             $bits(e8), e8, $size(a16), $bits(a16[0]), a16[0], a16[3],
             u_sub.bw, u_sub.masked, fn_out, cast_out);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("param_cls_scoped_typedef_basic.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text,
            "V16=16:abcd V24=24:123456 P12=24:a55:3cc U16=beef:42\n"
            "E8=8:2 A16=4:16:1234:5678 SUB=10:3ff FN=cafe CAST=345\n");
}

TEST(UvmTbLoweringTest, MultiSegmentClassScopedTypedefAndGenerate) {
  constexpr std::string_view kSv = R"(
package mseg_pkg;
  class Helper #(int K = 4);
    typedef logic [K-1:0] word_t;
  endclass

  class Outer #(int W = 4);
    class Inner #(int N = 8);
      typedef logic [N-1:0] inner_vec_t;
      typedef struct packed {
        logic [N-1:0] v;
        logic flag;
      } inner_pkt_t;
    endclass
    typedef Helper#(W) helper_t;
  endclass

  class Base #(int W = 8);
    typedef logic [W-1:0] base_vec_t;
  endclass

  class Derived #(int W = 8) extends Base#(W);
  endclass
endpackage

module top;
  int gen_bw[2];
  int gen_val[2];
  genvar g;
  generate
    for (g = 0; g < 2; g = g + 1) begin : gen_b
      localparam int GW = (g + 1) * 8;
      mseg_pkg::Outer#(4)::Inner#(GW)::inner_vec_t gv;
      initial begin
        gv = 32'hFFFF_FFFF;
        gen_bw[g] = $bits(gv);
        gen_val[g] = gv;
      end
    end
  endgenerate

  initial begin
    automatic mseg_pkg::Outer#(4)::Inner#(12)::inner_vec_t iv;
    automatic mseg_pkg::Outer#(4)::Inner#(16)::inner_pkt_t ip;
    automatic mseg_pkg::Outer#(20)::helper_t::word_t hw;
    automatic mseg_pkg::Derived#(16)::base_vec_t dv;
    #1;
    iv = 32'hFFFF;
    ip.v = 16'h1A2B;
    ip.flag = 1'b1;
    hw = 32'hFF_FFFF;
    dv = 32'h12_3456;
    $display("IV=%0d:%0h IP=%0d:%0h:%0d HW=%0d:%0h DV=%0d:%0h GEN=%0d:%0h,%0d:%0h",
             $bits(iv), iv, $bits(ip), ip.v, ip.flag, $bits(hw), hw, $bits(dv), dv,
             gen_bw[0], gen_val[0], gen_bw[1], gen_val[1]);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("multi_seg_cls_scoped_typedef_gen.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text,
            "IV=12:fff IP=17:1a2b:1 HW=20:fffff DV=16:3456 GEN=8:ff,16:ffff\n");
}

TEST(UvmTbLoweringTest, PackageTypedefAliasesChainedCrossPkgAndIsolation) {
  constexpr std::string_view kSv = R"(
package alias_a_pkg;
  localparam int W = 12;
  typedef logic [W-1:0] vec_t;
  typedef vec_t vec_b_t;
  typedef vec_b_t vec_c_t;
  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
  } pkt_t;
  typedef pkt_t pkt_alias_t;
  typedef enum logic [2:0] { S0 = 3'd1, S1 = 3'd5 } state_t;
  typedef state_t state_alias_t;
  typedef logic [7:0] row_t [3];
  typedef row_t row_alias_t;

  class Box #(int N = 8);
    typedef logic [N-1:0] elem_t;
  endclass
endpackage

package alias_b_pkg;
  import alias_a_pkg::*;
  typedef vec_c_t x_vec_t;
  typedef pkt_alias_t x_pkt_t;
  typedef state_alias_t x_state_t;
  typedef row_alias_t x_row_t;
  typedef alias_a_pkg::Box#(20)::elem_t x_box_t;
  typedef x_box_t x_box_alias_t;
endpackage

module imp_user;
  import alias_b_pkg::*;
  int ub_pkt_bits;
  int ub_box_bits;
  int ub_a;
  initial begin
    automatic x_pkt_t p;
    automatic x_box_alias_t b;
    p.a = 8'h5A;
    p.b = 8'hC3;
    b = 20'hABCDE;
    ub_pkt_bits = $bits(p);
    ub_box_bits = $bits(b);
    ub_a = p.a;
  end
endmodule

module top;
  // Shadowing names inside caller must NOT leak into alias_b_pkg typedef chasing.
  localparam int W = 32;
  typedef logic [31:0] vec_c_t;
  typedef int pkt_t;

  imp_user u_imp();

  initial begin
    typedef int vec_t;
    automatic alias_b_pkg::x_vec_t xv;
    automatic alias_b_pkg::x_pkt_t xp;
    automatic alias_b_pkg::x_state_t xs;
    automatic alias_b_pkg::x_row_t xr;
    automatic alias_b_pkg::x_box_alias_t xb;
    #1;
    xv = 32'h12345;
    xp.a = 8'hAB;
    xp.b = 8'hCD;
    xs = alias_a_pkg::S1;
    xr[2] = 8'h7E;
    xb = 32'h12_3456;
    $display("XV=%0d:%0h XP=%0d:%0h:%0h XS=%0d:%0d XR=%0d:%0d:%0h XB=%0d:%0h IMP=%0d:%0d:%0h",
             $bits(xv), xv, $bits(xp), xp.a, xp.b, $bits(xs), xs,
             $size(xr), $bits(xr[0]), xr[2], $bits(xb), xb,
             u_imp.ub_pkt_bits, u_imp.ub_box_bits, u_imp.ub_a);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("pkg_typedef_aliases_cross_pkg.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text,
            "XV=12:345 XP=16:ab:cd XS=3:5 XR=3:8:7e XB=20:23456 IMP=16:20:5a\n");
}

TEST(UvmTbLoweringTest, ModuleTypedefAndClassTypedefGenBlockIsolation) {
  constexpr std::string_view kSv = R"(
module top;
  localparam int W = 8;
  typedef logic [W-1:0] base_t;
  typedef base_t alias_t;

  class LocalC;
    typedef logic [W-1:0] c_vec_t;
    typedef logic [7:0] c_arr_t [W];
  endclass

  int r_alias_bits;
  int r_cvec_bits;
  int r_carr_sz;

  generate
    if (1) begin : g_shadow
      localparam int W = 24;
      initial begin
        typedef logic [31:0] base_t;
        automatic alias_t a;
        automatic LocalC::c_vec_t cv;
        automatic LocalC::c_arr_t ca;
        a = 32'hFFFF;
        cv = 32'hFFFF;
        r_alias_bits = $bits(a);
        r_cvec_bits = $bits(cv);
        r_carr_sz = $size(ca);
      end
    end
  endgenerate

  initial begin
    #1;
    $display("AB=%0d CV=%0d CA=%0d", r_alias_bits, r_cvec_bits, r_carr_sz);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("mod_td_cls_td_gen_iso.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "AB=8 CV=8 CA=8\n");
}

TEST(UvmTbLoweringTest, ModuleImportPrecedenceAndLocalClassShadowsWildcard) {
  constexpr std::string_view kSv = R"(
package imp_a_pkg;
  typedef logic [7:0] t;
  typedef logic [7:0] C;
endpackage

package imp_b_pkg;
  typedef logic [15:0] t;
endpackage

module m_exp_after_wild;
  import imp_a_pkg::*;
  import imp_b_pkg::t;
  int bw;
  initial begin
    automatic t v;
    bw = $bits(v);
  end
endmodule

module m_wild_after_exp;
  import imp_b_pkg::t;
  import imp_a_pkg::*;
  int bw;
  initial begin
    automatic t v;
    bw = $bits(v);
  end
endmodule

module m_local_cls_shadow;
  import imp_a_pkg::*;
  class C #(int W = 8);
    static function int get_w();
      return W;
    endfunction
  endclass
  int w_def;
  int w_spec;
  initial begin
    automatic C h0;
    automatic C#(12) h1;
    h0 = new();
    h1 = new();
    w_def = h0.get_w();
    w_spec = h1.get_w();
  end
endmodule

module top;
  m_exp_after_wild u1();
  m_wild_after_exp u2();
  m_local_cls_shadow u3();
  initial begin
    #1;
    $display("E1=%0d E2=%0d C0=%0d C1=%0d", u1.bw, u2.bw, u3.w_def, u3.w_spec);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("mod_imp_prec_cls_shadow.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "E1=16 E2=16 C0=8 C1=12\n");
}

TEST(UvmTbLoweringTest, PackageExportStarStarReexportedClassScopedTypedef) {
  constexpr std::string_view kSv = R"(
package exp_a_pkg;
  class Box #(int W = 8);
    typedef logic [W-1:0] vec_t;
  endclass
  typedef Box#(16)::vec_t box_t;
  typedef box_t box_alias_t;
endpackage

package exp_b_pkg;
  import exp_a_pkg::*;
  export *::*;
endpackage

module top;
  initial begin
    automatic exp_b_pkg::box_t b1;
    automatic exp_b_pkg::box_alias_t b2;
    b1 = 32'h0001_ABCD;
    b2 = 32'h00FF_5678;
    $display("B1=%0d:%0h B2=%0d:%0h", $bits(b1), b1, $bits(b2), b2);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("pkg_export_star_cls_td.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "B1=16:abcd B2=16:5678\n");
}

TEST(UvmTbLoweringTest, ChainedClassUnpackedArrayTypedefs) {
  constexpr std::string_view kSv = R"(
class MatC #(int W = 8);
  typedef logic [W-1:0] row_t [4];
  typedef row_t mat_t [2];
endclass

class Holder;
  MatC#(16)::mat_t f;
endclass

module top;
  MatC#(16)::mat_t m_sig;
  initial begin
    automatic Holder h;
    h = new();
    m_sig[1][3] = 16'hABCD;
    h.f[0][2] = 16'h4321;
    h.f[1][3] = 16'h9876;
    $display("MBITS=%0d S1=%0d S2=%0d EW=%0d MV=%0h HS1=%0d HS2=%0d HF=%0h,%0h",
             $bits(m_sig), $size(m_sig, 1), $size(m_sig, 2), $bits(m_sig[0][0]), m_sig[1][3],
             $size(h.f, 1), $size(h.f, 2), h.f[0][2], h.f[1][3]);
  end
endmodule
)";

  auto compiled =
      frontend::CompileStringWithDiagnostics("chained_cls_unpacked_arr_td.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "MBITS=128 S1=2 S2=4 EW=16 MV=abcd HS1=2 HS2=4 HF=4321,9876\n");
}

TEST(UvmTbLoweringTest, PkgClassStructAliasDefaultAndMultiHopClassArrayTypedef) {
  constexpr std::string_view kSv = R"(
package st_cls_pkg;
  class C #(int W = 8);
    typedef struct {
      logic [W-1:0] data;
      int tag = 42;
    } base_s;
    typedef base_s alias_s;
  endclass
endpackage

package hijacker_pkg;
  class Helper #(int W = 8);
    typedef logic [W-1:0] arr_t [9];
  endclass
endpackage

package arr_hop_pkg;
  class Helper #(int W = 8);
    typedef logic [W-1:0] arr_t [3];
  endclass
  class Outer #(int W = 8);
    typedef Helper#(W) helper_t;
    typedef helper_t::arr_t outer_arr_t;
    typedef Helper#(W)::arr_t direct_arr_t;
  endclass
endpackage

module top;
  class Helper #(int W = 8);
    typedef logic [W-1:0] arr_t [7];
  endclass
  initial begin
    import hijacker_pkg::*;
    automatic st_cls_pkg::C#(16)::alias_s s;
    automatic arr_hop_pkg::Outer#(16)::outer_arr_t oa;
    automatic arr_hop_pkg::Outer#(16)::direct_arr_t da;
    s.data = 16'hCAFE;
    oa[0] = 16'h1111;
    oa[2] = 16'h3333;
    da[0] = 16'h4444;
    da[2] = 16'h6666;
    $display("ST=%0d:%0h:%0d OA=%0d:%0d:%0h:%0h DA=%0d:%0d:%0h:%0h",
             $bits(s.data), s.data, s.tag, $size(oa), $bits(oa[0]), oa[0], oa[2],
             $size(da), $bits(da[0]), da[0], da[2]);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("pkg_cls_struct_alias_and_hop_arr.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "ST=16:cafe:42 OA=3:16:1111:3333 DA=3:16:4444:6666\n");
}

TEST(UvmTbLoweringTest, UnitTypedefVsUnimportedPkgClassAndModImportClassShadow) {
  constexpr std::string_view kSv = R"(
package unused_pkg;
  class item_t;
    int v;
  endclass
endpackage

package used_cls_pkg;
  class item_t;
    int v;
    function new();
      v = 99;
    endfunction
  endclass

  function int pkg_fn_v();
    automatic item_t h;
    h = new();
    return h.v;
  endfunction
endpackage

typedef logic [15:0] item_t;

class Outer;
  class item_t;
    int v;
    function new();
      v = 55;
    endfunction
  endclass
  static function int get_nested();
    automatic item_t h;
    h = new();
    return h.v;
  endfunction
endclass

module m_unit_td;
  int bw;
  int val;
  initial begin
    automatic item_t x;
    x = 32'h0001_ABCD;
    bw = $bits(x);
    val = x;
  end
endmodule

module m_imp_cls;
  import used_cls_pkg::*;
  int cv;
  initial begin
    automatic item_t h;
    h = new();
    cv = h.v;
  end
endmodule

module m_local_imp_cls;
  int lv;
  initial begin
    import used_cls_pkg::*;
    automatic item_t h;
    h = new();
    lv = h.v;
  end
endmodule

module m_mod_cls_sibling;
  class item_t;
    int v;
    function new();
      v = 66;
    endfunction
  endclass
  class Worker #(type T = item_t);
    static item_t s;
    static function int get_sib();
      automatic T h;
      h = new();
      s = new();
      return h.v + s.v;
    endfunction
  endclass
  int sv;
  initial begin
    sv = Worker::get_sib();
  end
endmodule

module top;
  m_unit_td u1();
  m_imp_cls u2();
  m_local_imp_cls u3();
  m_mod_cls_sibling u4();
  int pv;
  int nv;
  initial begin
    #1;
    pv = used_cls_pkg::pkg_fn_v();
    nv = Outer::get_nested();
    $display("BW=%0d VAL=%0h CV=%0d PV=%0d LV=%0d NV=%0d SV=%0d",
             u1.bw, u1.val, u2.cv, pv, u3.lv, nv, u4.sv);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("unit_td_vs_unimported_cls_and_imp.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "BW=16 VAL=abcd CV=99 PV=99 LV=99 NV=55 SV=132\n");
}

TEST(UvmTbLoweringTest, InnerClassShadowsModulePkgAndBlockTypedefs) {
  constexpr std::string_view kSv = R"(
package blk_cls_pkg;
  class item_t;
    int v;
    function new();
      v = 51;
    endfunction
  endclass
endpackage

package pkg_shadow;
  typedef logic [15:0] item_t;
  class PkgOuter;
    class item_t;
      int v;
      function new();
        v = 41;
      endfunction
    endclass
    static function int get_v();
      automatic item_t h;
      h = new();
      return h.v;
    endfunction
  endclass
  function int get_td_bits();
    automatic item_t x;
    return $bits(x);
  endfunction
endpackage

module top;
  typedef logic [15:0] item_t;
  class ModOuter;
    class item_t;
      int v;
      function new();
        v = 31;
      endfunction
    endclass
    static function int get_v();
      automatic item_t h;
      h = new();
      return h.v;
    endfunction
  endclass

  int bv;
  initial begin
    import blk_cls_pkg::*;
    automatic item_t h;
    h = new();
    bv = h.v;
  end

  initial begin
    automatic item_t mt;
    #1;
    $display("MV=%0d MB=%0d PV=%0d PB=%0d BV=%0d",
             ModOuter::get_v(), $bits(mt), pkg_shadow::PkgOuter::get_v(),
             pkg_shadow::get_td_bits(), bv);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("inner_cls_shadows_scope_typedefs.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "MV=31 MB=16 PV=41 PB=16 BV=51\n");
}

TEST(UvmTbLoweringTest, ParamClassTypedefAliasingPkgQualifiedStructDefaultInit) {
  constexpr std::string_view kSv = R"(
package types_pkg;
  typedef struct {
    logic [15:0] data;
    int tag = 77;
  } base_s;
endpackage

typedef struct {
  logic [15:0] data;
  int tag = 11;
} my_s;

class Wrap #(int W = 8);
  typedef types_pkg::base_s my_s;
  typedef struct {
    logic [W-1:0] data;
    int tag = 88;
  } base_s;
endclass

package p_mid;
  typedef int base_s;
  typedef Wrap#(16)::base_s alias_s;
  typedef Wrap::base_s alias_def_s;
endpackage

typedef Wrap#(16)::base_s unit_alias_s;

class CallerUnit;
  class Wrap #(int W = 8);
    typedef struct {
      logic [W-1:0] data;
      int tag = 33;
    } base_s;
  endclass
  typedef unit_alias_s my_s;
  static function int get_tag();
    automatic my_s s;
    return s.tag;
  endfunction
endclass

class ShadowWrap #(int W = 8);
  typedef struct {
    logic [W-1:0] data;
    int tag = 44;
  } base_s;
endclass

class CallerTd;
  typedef ShadowWrap Wrap;
  static function int get_tag();
    automatic p_mid::alias_def_s s;
    return s.tag;
  endfunction
endclass

package shadow_pkg;
  class Wrap #(int W = 8);
    typedef struct {
      logic [W-1:0] data;
      int tag = 22;
    } base_s;
  endclass
endpackage

package caller_pkg;
  class Caller;
    class Wrap #(int W = 8);
      typedef struct {
        logic [W-1:0] data;
        int tag = 33;
      } base_s;
    endclass
    static function int get_tag();
      automatic p_mid::alias_s s;
      return s.tag;
    endfunction
  endclass
endpackage

module top;
  int blk_imp_tag;
  int blk_td_tag;
  initial begin
    import shadow_pkg::*;
    typedef ShadowWrap Wrap;
    automatic p_mid::alias_s bs;
    automatic p_mid::alias_def_s bsd;
    blk_imp_tag = bs.tag;
    blk_td_tag = bsd.tag;
  end

  initial begin
    automatic Wrap#(16)::my_s s1;
    automatic p_mid::alias_s s2;
    automatic my_s su;
    automatic int ct;
    automatic int td;
    automatic int cu;
    #1;
    s1.data = 16'hBEEF;
    s2.data = 16'hCAFE;
    ct = caller_pkg::Caller::get_tag();
    td = CallerTd::get_tag();
    cu = CallerUnit::get_tag();
    $display("S1=%0h:%0d S2=%0h:%0d SU=%0d CT=%0d TD=%0d CU=%0d BI=%0d BT=%0d",
             s1.data, s1.tag, s2.data, s2.tag, su.tag, ct, td, cu, blk_imp_tag, blk_td_tag);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("param_cls_td_pkg_struct_default.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "S1=beef:77 S2=cafe:88 SU=11 CT=88 TD=88 CU=88 BI=88 BT=88\n");
}

TEST(UvmTbLoweringTest, PkgClassAndExplicitImportShadowWildcardTypedef) {
  constexpr std::string_view kSv = R"(
package p_wild;
  typedef logic [15:0] item_t;
endpackage

package p_exp;
  class item_t;
    int v;
    function new();
      v = 71;
    endfunction
  endclass
endpackage

package p_local_cls;
  import p_wild::*;
  class item_t;
    int v;
    function new();
      v = 61;
    endfunction
  endclass
  function int get_v();
    automatic item_t h;
    h = new();
    return h.v;
  endfunction
endpackage

package p_exp_imp;
  import p_wild::*;
  import p_exp::item_t;
  function int get_v();
    automatic item_t h;
    h = new();
    return h.v;
  endfunction
endpackage

package p_wild_only;
  import p_wild::*;
  function int get_bits();
    automatic item_t x;
    return $bits(x);
  endfunction
endpackage

module top;
  initial begin
    $display("LC=%0d EI=%0d WB=%0d",
             p_local_cls::get_v(), p_exp_imp::get_v(), p_wild_only::get_bits());
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("pkg_cls_exp_imp_shadow_wild_td.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "LC=61 EI=71 WB=16\n");
}

TEST(UvmTbLoweringTest, InnerNestedClassShadowsEnclosingClassTypedef) {
  constexpr std::string_view kSv = R"(
class Outer;
  typedef logic [15:0] item_t;
  class Inner;
    class item_t;
      int v;
      function new();
        v = 81;
      endfunction
    endclass
    static function int get_v();
      automatic item_t h;
      h = new();
      return h.v;
    endfunction
  endclass
  static function int get_outer_bits();
    automatic item_t x;
    return $bits(x);
  endfunction
endclass

module top;
  initial begin
    $display("IV=%0d OB=%0d", Outer::Inner::get_v(), Outer::get_outer_bits());
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("inner_nested_cls_shadows_enc_td.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "IV=81 OB=16\n");
}

TEST(UvmTbLoweringTest, ExplicitPkgAndUnitParameterizedOuterNestedClass) {
  constexpr std::string_view kSv = R"(
package nested_p;
  class Inner;
    int v;
    function new();
      v = 999;
    endfunction
  endclass
  class Outer #(int N = 4);
    class Inner;
      int v;
      function new();
        v = 61;
      endfunction
    endclass
    class PInner #(int M = 2);
      int v;
      function new();
        v = M * 10 + 1;
      endfunction
    endclass
  endclass
endpackage

class Inner;
  int v;
  function new();
    v = 888;
  endfunction
endclass

class UnitOuter #(int N = 4);
  class Inner;
    int v;
    function new();
      v = 72;
    endfunction
  endclass
  class PInner #(int M = 2);
    int v;
    function new();
      v = M * 10 + 2;
    endfunction
  endclass
endclass

module top;
  initial begin
    automatic nested_p::Outer#(6)::Inner hp;
    automatic $unit::UnitOuter#(7)::Inner hu;
    automatic UnitOuter#(8)::Inner ub;
    automatic nested_p::Outer#(6)::PInner#(5) hpp;
    automatic $unit::UnitOuter#(7)::PInner#(8) hup;
    automatic nested_p::Inner tp;
    automatic $unit::Inner tu;
    hp = new();
    hu = new();
    ub = new();
    hpp = new();
    hup = new();
    tp = new();
    tu = new();
    $display("HP=%0d HU=%0d UB=%0d HPP=%0d HUP=%0d TP=%0d TU=%0d",
             hp.v, hu.v, ub.v, hpp.v, hup.v, tp.v, tu.v);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("explicit_pkg_unit_param_outer_nested.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "HP=61 HU=72 UB=72 HPP=51 HUP=82 TP=999 TU=888\n");
}

TEST(UvmTbLoweringTest, TypedefHopIsolatesCallerLocalFrameAndGenerateParams) {
  constexpr std::string_view kSv = R"(
package iso_param_pkg;
  localparam int W = 12;
  class Wrap #(int N = 8);
    typedef struct {
      logic [N-1:0] data;
      int tag = N + 100;
    } struct_t;
  endclass
  class Helper #(int N = 8);
    typedef logic [7:0] arr_t [N];
  endclass
  typedef Wrap#(W)::struct_t pkg_s_t;
  typedef Helper#(W)::arr_t pkg_a_t;
endpackage

module top;
  localparam int W = 6;
  typedef iso_param_pkg::Wrap#(W)::struct_t mod_s_t;
  typedef iso_param_pkg::Helper#(W)::arr_t mod_a_t;
  int g_pt, g_pa, g_mt, g_ma;
  int l_pt, l_pa, l_mt, l_ma;
  int v_pt, v_pa, v_mt, v_ma;

  generate
    if (1) begin : g_shadow
      localparam int W = 20;
      initial begin
        automatic iso_param_pkg::pkg_s_t ps;
        automatic iso_param_pkg::pkg_a_t pa;
        automatic mod_s_t ms;
        automatic mod_a_t ma;
        g_pt = ps.tag;
        g_pa = $size(pa);
        g_mt = ms.tag;
        g_ma = $size(ma);
      end
    end
  endgenerate

  initial begin
    localparam int W = 28;
    automatic iso_param_pkg::pkg_s_t ps;
    automatic iso_param_pkg::pkg_a_t pa;
    automatic mod_s_t ms;
    automatic mod_a_t ma;
    l_pt = ps.tag;
    l_pa = $size(pa);
    l_mt = ms.tag;
    l_ma = $size(ma);
  end

  initial begin
    automatic int W;
    automatic iso_param_pkg::pkg_s_t ps;
    automatic iso_param_pkg::pkg_a_t pa;
    automatic mod_s_t ms;
    automatic mod_a_t ma;
    W = 99;
    v_pt = ps.tag;
    v_pa = $size(pa);
    v_mt = ms.tag;
    v_ma = $size(ma);
  end

  initial begin
    #1;
    $display("G=%0d:%0d:%0d:%0d L=%0d:%0d:%0d:%0d V=%0d:%0d:%0d:%0d",
             g_pt, g_pa, g_mt, g_ma, l_pt, l_pa, l_mt, l_ma, v_pt, v_pa, v_mt, v_ma);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("td_hop_isolates_local_and_gen_params.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "G=112:12:106:6 L=112:12:106:6 V=112:12:106:6\n");
}

TEST(UvmTbLoweringTest, InheritedNestedClassShadowsEnclosingImportAndTypedef) {
  constexpr std::string_view kSv = R"(
package shadow_imp_pkg;
  class item_t;
    int v;
    function new();
      v = 99;
    endfunction
  endclass
endpackage

module top;
  import shadow_imp_pkg::*;
  typedef logic [15:0] td_item_t;
  class Base;
    class item_t;
      int v;
      function new();
        v = 45;
      endfunction
    endclass
    class td_item_t;
      int v;
      function new();
        v = 54;
      endfunction
    endclass
  endclass
  class Derived extends Base;
    static function int get_vals();
      automatic item_t h1;
      automatic td_item_t h2;
      h1 = new();
      h2 = new();
      return h1.v * 100 + h2.v;
    endfunction
  endclass

  initial begin
    automatic item_t imp_h;
    automatic td_item_t td_x;
    imp_h = new();
    $display("DV=%0d IMP=%0d TDB=%0d", Derived::get_vals(), imp_h.v, $bits(td_x));
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("inherited_nested_cls_shadow_imp_td.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "DV=4554 IMP=99 TDB=16\n");
}

TEST(UvmTbLoweringTest, NestedClassAliasDoesNotHijackOuterTypedefs) {
  constexpr std::string_view kSv = R"(
class Outer;
  class Alias;
    localparam int X = 99;
    typedef logic [31:0] t;
  endclass
  class key_t;
    int dummy;
  endclass
  static function int inner_x();
    return Alias::X;
  endfunction
endclass

class RealC;
  localparam int X = 42;
  typedef logic [15:0] t;
endclass

module top;
  typedef RealC Alias;
  typedef string key_t;
  int aa[key_t];
  initial begin
    automatic Alias::t v;
    v = 32'h0001_CAFE;
    aa["hi"] = 77;
    $display("AX=%0d AB=%0d AV=%0h AA=%0d IX=%0d",
             Alias::X, $bits(v), v, aa["hi"], Outer::inner_x());
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("nested_cls_alias_no_hijack_outer_td.sv",
                                                         std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "AX=42 AB=16 AV=cafe AA=77 IX=99\n");
}

}  // namespace
