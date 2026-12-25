// =============================================================================
// svpp_uvm_tb_track2_test.cpp — End-to-End Compile + Simulate Regressions for:
//   - Pattern 1: `uvm_analysis_imp_decl(_SFX)` at $unit, in a package, and
//     nested inside an enclosing class; self-referential specialization with
//     struct-parameterized item types and `new("imp", this)` construction.
//   - Pattern 2: Unpacked struct-valued class parameters (`bus_cfg_t`),
//     real-to-integral coercion (`1e4`), positional / named / direct-pattern
//     specialization parity, `cfg.address` width resolution (`[cfg.address-1:0]`),
//     and wide (>64-bit) packed struct class parameters without truncation.
//   - Pattern 3a: Multi-hop typedef aliases (`pkg::MyItem`) to struct-parameterized
//     classes, scoped localparam reads (`MyItem::LCL_BASE`), and `randomize() with`.
//   - Pattern 3b: Parameterized sequence inheriting `base_seq #(bus_seq_item#(cfg))`
//     calling `req.randomize() with { ... }` alongside an uninstantiated template
//     class in the same package (plus strict error check on concrete classes).
//   - Pattern 3c: Class unpacked-array `localparam` / `parameter` (`ALL_OPCS[9]`,
//     typedef-carried dims, unsized `[]`, mixed positional + `default:`, `$unit`
//     enum in package class) assigned to member, local, and module arrays.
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

// =============================================================================
// Pattern 1: Analysis imp macro decl ($unit, package, and nested class)
// =============================================================================

TEST(UvmTbTrack2Test, Pattern1AnalysisImpDeclUnitPkgAndNestedClass) {
  constexpr std::string_view kSv = R"(
`define tb_analysis_imp_decl(SFX) \
class tb_analysis_imp``SFX #(type T = int, type IMP = int); \
  static int shared_writes = 0; \
  string name; \
  IMP m_imp; \
  function new(string n, IMP imp); \
    name = n; \
    m_imp = imp; \
  endfunction \
  function void write(T t); \
    shared_writes++; \
    m_imp.write``SFX(t); \
  endfunction \
endclass

// 1. Macro-expanded at $unit.
`tb_analysis_imp_decl(_port_u)

package imp_test_pkg;
  typedef struct {
    int address;
    int data;
    int pready_limit;
  } bus_cfg_t;

  parameter bus_cfg_t my_cfg = '{address: 64, data: 64, pready_limit: 1e4};

  class bus_seq_item #(parameter bus_cfg_t cfg = '{address: 32, data: 32, pready_limit: 100});
    logic [cfg.address-1:0] PADDR;
    logic [cfg.data-1:0] PDATA;
  endclass

  // 2. Macro-expanded inside a package.
  `tb_analysis_imp_decl(_port_a)

  class my_scoreboard;
    // 3. Macro-expanded as a nested class inside the enclosing class.
    `tb_analysis_imp_decl(_port_n)

    tb_analysis_imp_port_u #(bus_seq_item#(my_cfg), my_scoreboard) imp_u;
    imp_test_pkg::tb_analysis_imp_port_a #(bus_seq_item#(my_cfg), my_scoreboard) imp_a;
    tb_analysis_imp_port_n #(bus_seq_item#(my_cfg), my_scoreboard) imp_n;

    logic [63:0] seen_u;
    logic [63:0] seen_a;
    logic [63:0] seen_n;

    function new();
      imp_u = new("imp_u", this);
      imp_a = new("imp_a", this);
      imp_n = new("imp_n", this);
      seen_u = 64'h0;
      seen_a = 64'h0;
      seen_n = 64'h0;
    endfunction

    function void write_port_u(bus_seq_item#(my_cfg) t);
      seen_u = t.PADDR;
    endfunction

    function void write_port_a(bus_seq_item#(my_cfg) t);
      seen_a = t.PADDR ^ t.PDATA;
    endfunction

    function void write_port_n(bus_seq_item#(my_cfg) t);
      seen_n = t.PDATA;
    endfunction
  endclass
endpackage

module top;
  import imp_test_pkg::*;
  initial begin
    automatic my_scoreboard sb = new();
    automatic my_scoreboard::tb_analysis_imp_port_n #(bus_seq_item#(my_cfg), my_scoreboard) ext_n =
        new("ext_n", sb);
    automatic my_scoreboard::tb_analysis_imp_port_n #(bus_seq_item#(my_cfg), my_scoreboard) alias_n;
    automatic bus_seq_item#(my_cfg) item = new();
    automatic int cast_ok = 0;
    item.PADDR = 64'h0000_1234_5678_9ABC;
    item.PDATA = 64'h0000_0000_0000_00FF;
    sb.imp_u.write(item);
    sb.imp_a.write(item);
    sb.imp_n.write(item);
    ext_n.write(item);
    alias_n = sb.imp_n;
    cast_ok = $cast(sb.imp_n, ext_n);
    $display("U=%012h A=%012h N=%04h CAST=%0d SAME=%0d CNT=%0d", sb.seen_u, sb.seen_a, sb.seen_n,
             cast_ok, (alias_n != null),
             my_scoreboard::tb_analysis_imp_port_n#(bus_seq_item#(my_cfg), my_scoreboard)::shared_writes);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "tb_track2_pattern1_imp.sv"),
            "U=123456789abc A=123456789a43 N=00ff CAST=1 SAME=1 CNT=2\n");
}

TEST(UvmTbTrack2Test, Pattern1NestedBareAliasDoesNotShadowLaterTopLevelClass) {
  constexpr std::string_view kSv = R"(
package nested_shadow_pkg;
  class Outer;
    class item;
      function int kind();
        return 11;
      endfunction
    endclass
  endclass

  class item;
    function int kind();
      return 22;
    endfunction
  endclass
endpackage

module top;
  import nested_shadow_pkg::*;
  initial begin
    automatic item top_i = new();
    automatic Outer::item nested_i = new();
    $display("TOP=%0d NESTED=%0d", top_i.kind(), nested_i.kind());
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "tb_track2_pattern1_nested_shadow.sv"), "TOP=22 NESTED=11\n");
}

// =============================================================================
// Pattern 2: Struct-valued & wide (>64-bit) class parameters + cfg.address width
// =============================================================================

TEST(UvmTbTrack2Test, Pattern2StructValuedAndWidePackedClassParams) {
  constexpr std::string_view kSv = R"(
package cfg_param_pkg;
  typedef struct {
    int address;
    int data;
    int pready_limit;
  } bus_cfg_t;

  parameter bus_cfg_t my_cfg = '{address: 64, data: 64, pready_limit: 1e4};

  class bus_seq_item #(parameter bus_cfg_t cfg = '{address: 32, data: 32, pready_limit: 100});
    rand logic [cfg.address-1:0] PADDR;
    rand logic [cfg.data-1:0] PDATA;
    function int get_limit();
      return cfg.pready_limit;
    endfunction
    function int get_addr_bits();
      return $bits(PADDR);
    endfunction
  endclass

  typedef struct packed {
    logic [31:0] hi;
    logic [31:0] mid;
    logic [31:0] lo;
  } wide96_cfg_t;

  localparam wide96_cfg_t W_A = '{hi: 32'h1122_3344, mid: 32'h5566_7788, lo: 32'h99AA_BBCC};
  localparam wide96_cfg_t W_B = '{hi: 32'hDEAD_BEEF, mid: 32'h5566_7788, lo: 32'h99AA_BBCC};

  class wide_holder #(parameter wide96_cfg_t WCFG = '{hi: 32'h0, mid: 32'h0, lo: 32'h0});
    static int tag_hits = 0;
    function logic [31:0] get_hi();
      return WCFG.hi;
    endfunction
    function logic [31:0] get_lo();
      return WCFG.lo;
    endfunction
  endclass
  typedef struct {
    int width;
  } sub_cfg_t;

  typedef struct {
    sub_cfg_t sub;
    int depth;
  } nested_cfg_t;

  localparam nested_cfg_t NEST_CFG = '{sub: '{width: 48}, depth: 8};

  class nested_item #(parameter nested_cfg_t ncfg = '{sub: '{width: 16}, depth: 2});
    logic [ncfg.sub.width-1:0] payload;
    function int get_w();
      return $bits(payload);
    endfunction
  endclass
endpackage

module top;
  import cfg_param_pkg::*;
  initial begin
    automatic bus_seq_item#(my_cfg) t_pos = new();
    automatic bus_seq_item#(.cfg(my_cfg)) t_named = new();
    automatic bus_seq_item#('{address: 64, data: 64, pready_limit: 1e4}) t_pat = new();
    automatic bus_seq_item#() t_def = new();
    automatic wide_holder#(W_A) wa = new();
    automatic wide_holder#(W_B) wb = new();
    automatic nested_item#(NEST_CFG) ni = new();

    t_pos.PADDR = 64'h0;
    t_pos.PADDR[33:0] = 34'h2_ABCD_1234;
    t_pos.PADDR[47:34] = 14'h1555;
    t_named = t_pos;
    t_pat = t_named;

    wide_holder#(W_A)::tag_hits = 11;
    wide_holder#(W_B)::tag_hits = 22;

    $display("BITS=%0d,%0d,%0d HI=%04h LO=%09h LIM=%0d,%0d WA=%08h,%08h,%0d WB=%08h,%0d NW=%0d",
             t_pat.get_addr_bits(), t_def.get_addr_bits(), $bits(t_pos.PADDR),
             t_pat.PADDR[47:34], t_pat.PADDR[33:0],
             t_pat.get_limit(), t_def.get_limit(),
             wa.get_hi(), wa.get_lo(), wide_holder#(W_A)::tag_hits,
             wb.get_hi(), wide_holder#(W_B)::tag_hits, ni.get_w());
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "tb_track2_pattern2_struct_wide.sv", /*enable_crv=*/true),
            "BITS=64,32,64 HI=1555 LO=2abcd1234 LIM=10000,100 WA=11223344,99aabbcc,11 "
            "WB=deadbeef,22 NW=48\n");
}

// =============================================================================
// Pattern 3a: Multi-hop typedef alias + scoped localparams + randomize() with
// =============================================================================

TEST(UvmTbTrack2Test, Pattern3aMultiHopTypedefLocalparamsAndInlineRandomize) {
  constexpr std::string_view kSv = R"(
package p3a_pkg;
  typedef struct {
    int address;
    int data;
    int pready_limit;
  } bus_cfg_t;

  parameter bus_cfg_t my_cfg = '{address: 64, data: 64, pready_limit: 1e4};

  class bus_seq_item #(parameter bus_cfg_t cfg = '{address: 32, data: 32, pready_limit: 100});
    localparam int LCL_BASE = cfg.address;
    localparam int LCL_CNT = 4;
    rand logic [7:0] dest;
    rand logic [cfg.address-1:0] addr;
  endclass

  typedef bus_seq_item#(my_cfg) base_item_t;
  typedef base_item_t MyItem;
endpackage

module top;
  import p3a_pkg::*;
  initial begin
    automatic p3a_pkg::MyItem txn = new();
    automatic logic [7:0] d = 8'h5A;
    automatic int ok = 0;
    ok = txn.randomize() with { dest == d; addr == 64'h0000_CAFE_0000_0042; };
    $display("OK=%0d BASE=%0d,%0d CNT=%0d DEST=%02h ADDR=%012h",
             ok, p3a_pkg::MyItem::LCL_BASE, MyItem::LCL_BASE, MyItem::LCL_CNT,
             txn.dest, txn.addr);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "tb_track2_pattern3a_alias_crv.sv", /*enable_crv=*/true),
            "OK=1 BASE=64,64 CNT=4 DEST=5a ADDR=cafe00000042\n");
}

// =============================================================================
// Pattern 3b: Parameterized sequence base + req.randomize() with + uninstantiated template
// =============================================================================

TEST(UvmTbTrack2Test, Pattern3bParameterizedSeqBaseAndUninstantiatedTemplate) {
  constexpr std::string_view kSv = R"(
package p3b_pkg;
  typedef struct {
    int address;
    int data;
    int pready_limit;
  } bus_cfg_t;

  parameter bus_cfg_t my_cfg = '{address: 64, data: 64, pready_limit: 1e4};

  class base_item;
    int id;
  endclass

  class bus_seq_item #(parameter bus_cfg_t cfg = '{address: 32, data: 32, pready_limit: 100})
      extends base_item;
    rand logic [cfg.address-1:0] addr;
    rand logic [7:0] tag;
  endclass

  class base_seq #(type REQ = base_item);
    REQ req;
  endclass

  class my_seq #(parameter bus_cfg_t cfg = '{address: 32, data: 32, pready_limit: 100})
      extends base_seq #(bus_seq_item#(cfg));
    task body();
      int ok;
      req = new();
      ok = req.randomize() with { addr == 64'h1234_5678_9abc; tag == 8'h3C; };
      $display("SEQ_OK=%0d ADDR=%012h TAG=%02h BITS=%0d", ok, req.addr, req.tag, $bits(req.addr));
    endtask
  endclass

  // Never instantiated in top: unspecialized template body must not produce spurious errors.
  class unused_seq #(type ITEM_T = base_item) extends base_seq #(ITEM_T);
    task body();
      int ok;
      req = new();
      ok = req.randomize() with { addr == 64'h1; };
    endtask
  endclass
endpackage

module top;
  import p3b_pkg::*;
  initial begin
    automatic my_seq#(my_cfg) seq = new();
    seq.body();
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "tb_track2_pattern3b_seq_crv.sv", /*enable_crv=*/true),
            "SEQ_OK=1 ADDR=123456789abc TAG=3c BITS=64\n");
}

TEST(UvmTbTrack2Test, Pattern3bConcreteClassUnknownConstraintIdentStillRejected) {
  constexpr std::string_view kSv = R"(
package p3b_neg_pkg;
  class concrete_item;
    rand logic [7:0] valid_field;
  endclass

  class concrete_seq;
    concrete_item req;
    task body();
      int ok;
      req = new();
      ok = req.randomize() with { nonexistent_field == 8'h1; };
    endtask
  endclass
endpackage

module top;
  import p3b_neg_pkg::*;
  initial begin
    automatic concrete_seq s = new();
    s.body();
  end
endmodule
)";
  frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  const auto compiled =
      frontend::CompileStringWithDiagnostics("tb_track2_pattern3b_neg.sv", std::string(kSv), copts);
  EXPECT_TRUE(compiled.diagnostics.HasErrors());
}

// =============================================================================
// Pattern 3c: Class unpacked-array localparam/parameter (direct, typedef, [],
//             mixed positional + default:, and $unit enum in package class)
// =============================================================================

TEST(UvmTbTrack2Test, Pattern3cClassUnpackedArrayLocalparamsAndAssign) {
  constexpr std::string_view kSv = R"(
typedef enum logic [3:0] {
  OPC_NOP = 4'd0,
  OPC_RD  = 4'd1,
  OPC_WR  = 4'd2,
  OPC_CFG = 4'd3,
  OPC_FLS = 4'd4,
  OPC_BAR = 4'd5,
  OPC_TAG = 4'd6,
  OPC_ACK = 4'd7,
  OPC_END = 4'd8
} unit_opc_e;

package p3c_pkg;
  typedef unit_opc_e opc_arr9_t[9];

  class opc_cfg_c #(parameter unit_opc_e P_OPCS[4] = '{OPC_RD, OPC_WR, OPC_CFG, OPC_END});
    localparam unit_opc_e ALL_OPCS[9] = '{
      OPC_NOP, OPC_RD, OPC_WR, OPC_CFG, OPC_FLS, OPC_BAR, OPC_TAG, OPC_ACK, OPC_END
    };
    localparam opc_arr9_t TD_OPCS = '{
      OPC_END, OPC_ACK, OPC_TAG, OPC_BAR, OPC_FLS, OPC_CFG, OPC_WR, OPC_RD, OPC_NOP
    };
    localparam unit_opc_e DYN_OPCS[] = '{OPC_RD, OPC_FLS, OPC_END};
    localparam unit_opc_e MIXED_OPCS[5] = '{OPC_WR, OPC_BAR, default: OPC_NOP};

    unit_opc_e off_bay_opcs[9];
    unit_opc_e td_copy[9];
    unit_opc_e dyn_copy[3];
    unit_opc_e mixed_copy[5];
    unit_opc_e param_copy[4];

    function void load_all();
      off_bay_opcs = ALL_OPCS;
      td_copy = TD_OPCS;
      dyn_copy = DYN_OPCS;
      mixed_copy = MIXED_OPCS;
      param_copy = P_OPCS;
    endfunction
  endclass
endpackage

module top;
  import p3c_pkg::*;
  unit_opc_e mod_arr[9];

  initial begin
    automatic opc_cfg_c#() c = new();
    automatic opc_cfg_c#('{OPC_TAG, OPC_ACK, OPC_BAR, OPC_NOP}) c_ovr = new();
    automatic unit_opc_e loc_arr[9];
    c.load_all();
    c_ovr.load_all();
    loc_arr = opc_cfg_c#()::ALL_OPCS;
    mod_arr = opc_cfg_c#()::ALL_OPCS;

    $display("M=%0d,%0d,%0d T=%0d,%0d D=%0d,%0d,%0d X=%0d,%0d,%0d,%0d P=%0d,%0d O=%0d,%0d L=%0d,%0d A=%0d,%0d",
             c.off_bay_opcs[0], c.off_bay_opcs[4], c.off_bay_opcs[8],
             c.td_copy[0], c.td_copy[8],
             c.dyn_copy[0], c.dyn_copy[1], c.dyn_copy[2],
             c.mixed_copy[0], c.mixed_copy[1], c.mixed_copy[2], c.mixed_copy[4],
             c.param_copy[0], c.param_copy[3],
             c_ovr.param_copy[0], c_ovr.param_copy[3],
             loc_arr[2], loc_arr[7],
             mod_arr[1], mod_arr[8]);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "tb_track2_pattern3c_array_lp.sv"),
            "M=0,4,8 T=8,0 D=1,4,8 X=2,5,0,0 P=1,8 O=6,0 L=2,7 A=1,8\n");
}

TEST(UvmTbTrack2Test, Pattern3aExplicitPkgTypedefNotShadowedByLocalTypedef) {
  constexpr std::string_view kSv = R"(
package p_shadow_a;
  class box #(parameter int V = 1);
    localparam int LCL = V;
  endclass
  typedef box#(10) MyAlias;
endpackage

package p_shadow_b;
  import p_shadow_a::box;
  export p_shadow_a::box;
  typedef box#(99) MyAlias;
endpackage

module top;
  import p_shadow_a::*;
  class caller_c;
    typedef p_shadow_a::MyAlias MyAlias;
    function int check();
      return p_shadow_b::MyAlias::LCL;
    endfunction
  endclass
  initial begin
    automatic caller_c c = new();
    $display("A=%0d B=%0d C=%0d D=%0d", MyAlias::LCL, p_shadow_b::MyAlias::LCL, c.check(),
             p_shadow_b::box#(99)::LCL);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "tb_track2_pattern3a_pkg_shadow.sv"), "A=10 B=99 C=99 D=99\n");
}

}  // namespace
