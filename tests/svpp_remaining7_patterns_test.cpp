// =============================================================================
// svpp_remaining7_patterns_test.cpp — End-to-End Compile + Simulate Regressions
// covering all 7 Track B frontend/CLI patterns:
//   1. `bind` unmatched `.*` ports (`-relax_svbind`) + strict default & regular inst check.
//   2. Nested class access to enclosing class enums, localparams, typedefs,
//      static fields, and local/protected static methods.
//   3. Collision-aware per-package class registration & lookup (`pkg_a::shared_item`
//      vs `pkg_b::shared_item`) including localparams, OOB methods, and CRV.
//   4. Packed array of enums assigned `{N{ENUM_LIT}}` and concatenations while keeping
//      scalar enum IEEE §6.19.3–4 checks strict.
//   5. Class `localparam` unpacked arrays assigned to queues, descending fixed arrays,
//      local queue initializers, and inside module-local classes.
//   6. `foreach` `solve arr[j] before other[j]` (1D, 2D, class-body, and inline `with`).
//   7. Chained pure package function calls (including `export` re-exports) inside inline
//      `randomize() with` constraints under caller local-name shadowing.
// =============================================================================

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

namespace {

using namespace svpp;

std::string CollectDiagMessages(const frontend::CompileResult& compiled) {
  std::string errs;
  for (const auto& d : compiled.diagnostics.Diagnostics()) {
    errs += d.message + "\n";
  }
  return errs;
}

std::string RunSv(std::string_view sv, const char* filename, bool enable_crv = false,
                  bool relax_svbind = false) {
  frontend::CompileOptions copts;
  copts.features.enable_crv = enable_crv;
  copts.relax_svbind = relax_svbind;
  auto compiled = frontend::CompileStringWithDiagnostics(filename, std::string(sv), copts);
  if (compiled.diagnostics.HasErrors()) {
    ADD_FAILURE() << "Compile failed for " << filename << ":\n" << CollectDiagMessages(compiled);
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
// Item 1: `bind` unmatched `.*` ports (`-relax_svbind`)
// =============================================================================

TEST(Remaining7PatternsTest, Item1BindUnmatchedWildcardPortsRelaxAndStrict) {
  constexpr std::string_view kBindSv = R"(
interface mon_if(
  input logic       clk,
  input logic [7:0] data,
  input logic [7:0] missing_opt
);
  initial begin
    #2;
    $display("MON clk=%0b data=%0h missing=%0b", clk, data, ^missing_opt === 1'bx);
  end
endinterface

module target_m(input logic clk, input logic [7:0] data);
  logic [7:0] q;
  always_ff @(posedge clk) q <= data;
endmodule

module top;
  logic       clk = 0;
  logic [7:0] data = 8'hA5;
  target_m u_dut(.clk(clk), .data(data));
  bind target_m mon_if u_mon (.clk(clk), .*);
  initial begin
    #1 clk = 1;
    #5 $finish;
  end
endmodule
)";

  // 1a. Default strict mode MUST fail with E3023 and an actionable `-relax_svbind` note.
  {
    frontend::CompileOptions strict_opts;
    auto compiled = frontend::CompileStringWithDiagnostics("item1_strict.sv", std::string(kBindSv),
                                                           strict_opts);
    EXPECT_TRUE(compiled.diagnostics.HasErrors());
    ASSERT_EQ(compiled.diagnostics.ErrorCount(), 1u);
    EXPECT_EQ(compiled.diagnostics.Diagnostics()[0].code,
              DiagnosticCode::kElabBindUnmatchedWildcard);
    const std::string msgs = CollectDiagMessages(compiled);
    EXPECT_NE(msgs.find("relax_svbind"), std::string::npos) << msgs;
  }

  // 1b. With `relax_svbind = true` (Option A), compiles and simulates cleanly while emitting an
  // E3023 warning (`demoted_from_error == true`); unmatched input stays default X.
  {
    frontend::CompileOptions relax_opts;
    relax_opts.relax_svbind = true;
    auto compiled =
        frontend::CompileStringWithDiagnostics("item1_relax.sv", std::string(kBindSv), relax_opts);
    EXPECT_TRUE(compiled.Ok()) << CollectDiagMessages(compiled);
    EXPECT_EQ(compiled.diagnostics.ErrorCount(), 0u);
    ASSERT_EQ(compiled.diagnostics.WarningCount(), 1u);
    EXPECT_EQ(compiled.diagnostics.Diagnostics()[0].code,
              DiagnosticCode::kElabBindUnmatchedWildcard);
    EXPECT_TRUE(compiled.diagnostics.Diagnostics()[0].demoted_from_error);

    const std::string out = RunSv(kBindSv, "item1_relax_run.sv", false, /*relax_svbind=*/true);
    EXPECT_NE(out.find("MON clk=1 data=a5 missing=1"), std::string::npos) << out;
  }

  // 1b-2. `-relax_svbind` + `-Wno-bind-unmatched-wildcard` yields 0 warnings, `-Werror` promotes
  // back to error, and `--strict-ieee` rejects demotion.
  {
    frontend::CompileOptions quiet_opts;
    quiet_opts.relax_svbind = true;
    quiet_opts.diag_filter.AddDemoteToWarning("bind-unmatched-wildcard");
    quiet_opts.diag_filter.AddSuppress("bind-unmatched-wildcard");
    auto quiet_res =
        frontend::CompileStringWithDiagnostics("item1_quiet.sv", std::string(kBindSv), quiet_opts);
    EXPECT_TRUE(quiet_res.Ok()) << CollectDiagMessages(quiet_res);
    EXPECT_EQ(quiet_res.diagnostics.WarningCount(), 0u);

    frontend::CompileOptions werror_opts;
    werror_opts.relax_svbind = true;
    werror_opts.diag_filter.AddDemoteToWarning("bind-unmatched-wildcard");
    werror_opts.diag_filter.warnings_as_errors = true;
    werror_opts.diag_filter.AddPromoteToError("all");
    auto werror_res = frontend::CompileStringWithDiagnostics("item1_werror.sv",
                                                             std::string(kBindSv), werror_opts);
    EXPECT_TRUE(werror_res.diagnostics.HasErrors());
    EXPECT_EQ(werror_res.diagnostics.Diagnostics()[0].code,
              DiagnosticCode::kElabBindUnmatchedWildcard);

    frontend::CompileOptions strict_ieee_opts;
    strict_ieee_opts.relax_svbind = true;
    strict_ieee_opts.diag_filter.AddDemoteToWarning("bind-unmatched-wildcard");
    strict_ieee_opts.diag_filter.SetStrictIeee(true);
    auto strict_res = frontend::CompileStringWithDiagnostics(
        "item1_strict_ieee.sv", std::string(kBindSv), strict_ieee_opts);
    EXPECT_TRUE(strict_res.diagnostics.HasErrors());
    EXPECT_EQ(strict_res.diagnostics.Diagnostics()[0].code,
              DiagnosticCode::kElabBindUnmatchedWildcard);
  }

  // 1c. Regular module instantiation `.*` MUST STILL fail even with `relax_svbind = true`!
  constexpr std::string_view kRegInstSv = R"(
module child_m(input logic clk, input logic missing_port);
endmodule
module top;
  logic clk = 0;
  child_m u_c(.*);
endmodule
)";
  {
    frontend::CompileOptions relax_opts;
    relax_opts.relax_svbind = true;
    auto compiled = frontend::CompileStringWithDiagnostics("item1_reg_strict.sv",
                                                           std::string(kRegInstSv), relax_opts);
    EXPECT_TRUE(compiled.diagnostics.HasErrors());
  }

  // 1d. CLI `-relax_svbind` smoke test.
#ifdef SVPP_CLI_BIN_PATH
  {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_remaining7_item1_cli_smoke";
    std::filesystem::create_directories(tmp_dir);
    const auto sv_path = tmp_dir / "bind_relax_cli.sv";
    {
      std::ofstream ofs(sv_path);
      ofs << kBindSv;
    }
    const std::string strict_cmd =
        std::string("\"") + SVPP_CLI_BIN_PATH + "\" \"" + sv_path.string() + "\" >/dev/null 2>&1";
    EXPECT_NE(std::system(strict_cmd.c_str()), 0);
    const std::string relax_cmd = std::string("\"") + SVPP_CLI_BIN_PATH + "\" -relax_svbind \"" +
                                  sv_path.string() + "\" >/dev/null 2>&1";
    EXPECT_EQ(std::system(relax_cmd.c_str()), 0);
    const std::string relax_long_cmd = std::string("\"") + SVPP_CLI_BIN_PATH +
                                       "\" --relax-svbind \"" + sv_path.string() +
                                       "\" >/dev/null 2>&1";
    EXPECT_EQ(std::system(relax_long_cmd.c_str()), 0);
    const auto fl_path = tmp_dir / "bind_relax.f";
    {
      std::ofstream ofs(fl_path);
      ofs << "-relax_svbind\n" << sv_path.string() << "\n";
    }
    const std::string fl_cmd = std::string("\"") + SVPP_CLI_BIN_PATH + "\" -f \"" +
                               fl_path.string() + "\" >/dev/null 2>&1";
    EXPECT_EQ(std::system(fl_cmd.c_str()), 0);
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
  }
#endif
}

// =============================================================================
// Item 2: Nested class access to enclosing class enums, localparams, typedefs,
//         static fields, and local/protected static methods
// =============================================================================

TEST(Remaining7PatternsTest, Item2NestedClassAccessEnclosingStaticAndTypeMembers) {
  constexpr std::string_view kSv = R"(
package nested_pkg;
  class Outer;
    typedef enum logic [1:0] {
      MODE_IDLE = 2'd0,
      MODE_RUN  = 2'd2,
      MODE_DONE = 2'd3
    } mode_e;
    localparam int BASE_BIAS = 100;
    typedef logic [15:0] word_t;
    static int s_hits = 0;
    local static int s_secret = 7;

    local static function int add_secret(int x);
      return x + s_secret;
    endfunction

    protected static function int scale_val(int x);
      return x * 2;
    endfunction

    static function int bump_hits();
      s_hits = s_hits + 1;
      return s_hits;
    endfunction

    class Inner;
      localparam int INNER_OFF = BASE_BIAS + MODE_RUN;
      word_t last_word;
      mode_e cur_mode;

      function void run_step(int delta);
        int tmp;
        cur_mode = MODE_DONE;
        s_hits = s_hits + 2;
        tmp = add_secret(delta) + scale_val(INNER_OFF) + bump_hits;
        last_word = word_t'(tmp);
      endfunction
    endclass
  endclass
endpackage

module top;
  import nested_pkg::*;
  initial begin
    automatic Outer::Inner in_obj = new();
    in_obj.run_step(5);
    $display("NESTED mode=%0d word=%0d hits=%0d", in_obj.cur_mode, in_obj.last_word, Outer::s_hits);
  end
endmodule
)";
  // INNER_OFF = 100 + 2 = 102
  // s_hits += 2 -> 2; bump_hits -> 3 (returns 3)
  // tmp = (5 + 7) + (102 * 2) + 3 = 12 + 204 + 3 = 219
  const std::string out = RunSv(kSv, "item2_nested.sv");
  EXPECT_NE(out.find("NESTED mode=3 word=219 hits=3"), std::string::npos) << out;

  // Isolation check: inside a nested class, `$bits(stat_ok)` resolves enclosing static field (8),
  // whereas `$bits(inst_only)` MUST NOT match an enclosing non-static instance field (not 16).
  constexpr std::string_view kInstBitsIsolationSv = R"(
class OuterIso;
  logic [15:0] inst_only;
  static logic [7:0] stat_ok;
  class InnerIso;
    localparam int W_INST = $bits(inst_only);
    localparam int W_STAT = $bits(stat_ok);
  endclass
endclass
module top;
  initial begin
    $display("ISO inst=%0d stat=%0d", OuterIso::InnerIso::W_INST, OuterIso::InnerIso::W_STAT);
  end
endmodule
)";
  {
    auto compiled = frontend::CompileStringWithDiagnostics("item2_inst_bits_iso.sv",
                                                           std::string(kInstBitsIsolationSv), {});
    if (!compiled.diagnostics.HasErrors() && compiled.design.has_value()) {
      sim::Kernel kernel(*compiled.design);
      auto res = kernel.Run();
      ASSERT_TRUE(res.has_value());
      EXPECT_NE(res->stdout_text.find("stat=8"), std::string::npos) << res->stdout_text;
      EXPECT_EQ(res->stdout_text.find("inst=16"), std::string::npos) << res->stdout_text;
    }
  }
}

// =============================================================================
// Item 3: Collision-aware per-package class registration & lookup
// =============================================================================

TEST(Remaining7PatternsTest, Item3PerPackageCollidingClassNamesAndOobMethods) {
  constexpr std::string_view kSv = R"(
package pkg_a;
  class shared_item;
    localparam int LCL_BASE = 10;
    rand bit [7:0] tag;
    int a_only;
    extern function int compute();
  endclass

  function int shared_item::compute();
    return LCL_BASE + int'(tag) + a_only;
  endfunction
endpackage

package pkg_b;
  class shared_item;
    localparam int LCL_BASE = 200;
    rand bit [15:0] dest;
    int b_only;
    extern function int compute();
  endclass

  function int shared_item::compute();
    return LCL_BASE + int'(dest) + b_only;
  endfunction

  class runner_b;
    function int run_b();
      shared_item it = new();
      int ok;
      it.b_only = 5;
      ok = it.randomize() with { dest == shared_item::LCL_BASE + 16'd7; };
      if (!ok) return -1;
      return it.compute();
    endfunction
  endclass
endpackage

module top;
  initial begin
    automatic pkg_a::shared_item a = new();
    automatic pkg_b::runner_b rb = new();
    int res_a, res_b;
    a.tag = 8'd4;
    a.a_only = 3;
    res_a = a.compute();
    res_b = rb.run_b();
    $display("COLLIDE a=%0d b=%0d a_lcl=%0d b_lcl=%0d",
             res_a, res_b, pkg_a::shared_item::LCL_BASE, pkg_b::shared_item::LCL_BASE);
  end
endmodule
)";
  // res_a = 10 + 4 + 3 = 17; res_b = 200 + 207 + 5 = 412
  const std::string out = RunSv(kSv, "item3_pkg_collide.sv", /*enable_crv=*/true);
  EXPECT_NE(out.find("COLLIDE a=17 b=412 a_lcl=10 b_lcl=200"), std::string::npos) << out;

  // Isolation check 1: explicit `pkg_b::OnlyA` MUST NOT fall back to `pkg_a::OnlyA`.
  constexpr std::string_view kBadCrossPkgTypeSv = R"(
package pkg_a;
  class OnlyA;
    int x = 111;
  endclass
endpackage
package pkg_b;
  class OnlyB;
    int y = 222;
  endclass
endpackage
module top;
  initial begin
    automatic pkg_b::OnlyA bad = new();
    $display("BAD_X=%0d", bad.x);
  end
endmodule
)";
  {
    auto compiled = frontend::CompileStringWithDiagnostics("item3_bad_cross_pkg_type.sv",
                                                           std::string(kBadCrossPkgTypeSv), {});
    if (!compiled.diagnostics.HasErrors() && compiled.design.has_value()) {
      sim::Kernel kernel(*compiled.design);
      auto res = kernel.Run();
      ASSERT_TRUE(res.has_value());
      EXPECT_EQ(res->stdout_text.find("BAD_X=111"), std::string::npos) << res->stdout_text;
    }
  }

  // Negative check 2: explicit `pkg_b::Box#(8)` MUST NOT fall back to `pkg_a::Box#(8)`.
  constexpr std::string_view kBadCrossPkgSpecSv = R"(
package pkg_a;
  class Box #(int W = 4);
    bit [W-1:0] v;
  endclass
endpackage
package pkg_b;
  class Other;
    int z;
  endclass
endpackage
module top;
  initial begin
    automatic pkg_b::Box#(8) bad = new();
    $display("%0d", bad.v);
  end
endmodule
)";
  {
    auto compiled = frontend::CompileStringWithDiagnostics("item3_bad_cross_pkg_spec.sv",
                                                           std::string(kBadCrossPkgSpecSv), {});
    EXPECT_TRUE(compiled.diagnostics.HasErrors());
  }

  // Isolation check 3: unimplemented `extern` method on `pkg_b::Item` MUST NOT bind `pkg_a::Item`'s
  // OOB implementation.
  constexpr std::string_view kBadCrossPkgExternSv = R"(
package pkg_a;
  class Item;
    extern function int val();
  endclass
  function int Item::val();
    return 42;
  endfunction
endpackage
package pkg_b;
  class Item;
    extern function int val();
  endclass
endpackage
module top;
  initial begin
    automatic pkg_b::Item b = new();
    $display("B_VAL=%0d", b.val());
  end
endmodule
)";
  {
    auto compiled = frontend::CompileStringWithDiagnostics("item3_bad_cross_pkg_extern.sv",
                                                           std::string(kBadCrossPkgExternSv), {});
    if (!compiled.diagnostics.HasErrors() && compiled.design.has_value()) {
      const auto it = compiled.design->class_by_name.find("pkg_b::Item");
      ASSERT_NE(it, compiled.design->class_by_name.end());
      EXPECT_FALSE(compiled.design->classes[it->second.Index()].vtable.contains("val"));
      sim::Kernel kernel(*compiled.design);
      auto res = kernel.Run();
      ASSERT_TRUE(res.has_value());
      EXPECT_EQ(res->stdout_text.find("B_VAL=42"), std::string::npos) << res->stdout_text;
    }
  }

  // Isolation check 4: `$unit` OOB constraint on `shared_item` MUST NOT leak onto
  // `pkg_a::shared_item`.
  constexpr std::string_view kUnitOobConstraintIsoSv = R"(
package pkg_a;
  class shared_item;
    rand bit [7:0] tag;
    constraint c_a { tag == 8'd7; }
  endclass
endpackage

class shared_item;
  rand bit [7:0] tag;
  extern constraint c_unit;
endclass
constraint shared_item::c_unit { tag == 8'd99; }

module top;
  initial begin
    automatic pkg_a::shared_item a = new();
    automatic shared_item u = new();
    int oka, oku;
    oka = a.randomize();
    oku = u.randomize();
    $display("OOB_ISO oka=%0d atag=%0d oku=%0d utag=%0d", oka, a.tag, oku, u.tag);
  end
endmodule
)";
  {
    const std::string iso_out =
        RunSv(kUnitOobConstraintIsoSv, "item3_unit_oob_constraint_iso.sv", /*enable_crv=*/true);
    EXPECT_NE(iso_out.find("OOB_ISO oka=1 atag=7 oku=1 utag=99"), std::string::npos) << iso_out;
  }
}

// =============================================================================
// Item 4: Packed array of enums assigned `{N{ENUM_LIT}}` + strict scalar enum checks
// =============================================================================

TEST(Remaining7PatternsTest, Item4PackedArrayOfEnumsReplicateAndStrictScalarEnum) {
  constexpr std::string_view kGoodSv = R"(
module top;
  typedef enum logic [1:0] {
    E_IDLE = 2'd0,
    E_BUSY = 2'd1,
    E_HOLD = 2'd2
  } state_e;

  state_e [3:0] active_q = {4{E_IDLE}};
  state_e [3:0] next_q;

  initial begin
    automatic state_e [3:0] local_q = {4{E_BUSY}};
    next_q = {E_BUSY, E_IDLE, E_BUSY, E_IDLE};
    $display("ENUM_PA init=%0h local=%0h next=%0h e0=%0d e1=%0d",
             active_q, local_q, next_q, next_q[0], next_q[1]);
  end
endmodule
)";
  // local_q = 4 * 2'b01 = 8'b01_01_01_01 = 8'h55
  // next_q  = {2'b01, 2'b00, 2'b01, 2'b00} = 8'b01_00_01_00 = 8'h44, next_q[0]=0, next_q[1]=1
  const std::string out = RunSv(kGoodSv, "item4_good.sv");
  EXPECT_NE(out.find("ENUM_PA init=0 local=55 next=44 e0=0 e1=1"), std::string::npos) << out;

  // Negative check 1: scalar enum assigned raw integer literal MUST fail strict §6.19.3–4 check!
  constexpr std::string_view kBadIntSv = R"(
module top;
  typedef enum logic [1:0] { E_IDLE = 2'd0, E_BUSY = 2'd1 } state_e;
  initial begin
    automatic state_e s = 2'd1;
    $display("%0d", s);
  end
endmodule
)";
  {
    auto compiled =
        frontend::CompileStringWithDiagnostics("item4_bad_int.sv", std::string(kBadIntSv), {});
    EXPECT_TRUE(compiled.diagnostics.HasErrors());
  }

  // Negative check 2: scalar enum assigned replication `{1{E_IDLE}}` MUST still fail §6.19.3–4!
  constexpr std::string_view kBadRepSv = R"(
module top;
  typedef enum logic [1:0] { E_IDLE = 2'd0, E_BUSY = 2'd1 } state_e;
  initial begin
    automatic state_e s = {1{E_IDLE}};
    $display("%0d", s);
  end
endmodule
)";
  {
    auto compiled =
        frontend::CompileStringWithDiagnostics("item4_bad_rep.sv", std::string(kBadRepSv), {});
    EXPECT_TRUE(compiled.diagnostics.HasErrors());
  }
}

// =============================================================================
// Item 5: Class `localparam` unpacked arrays -> queues, descending arrays,
//         local queue initializers, and module-local classes
// =============================================================================

TEST(Remaining7PatternsTest, Item5ClassLocalparamUnpackedArrayGaps) {
  constexpr std::string_view kSv = R"(
package opc_pkg;
  typedef enum logic [3:0] {
    OPC_NOP  = 4'h0,
    OPC_RD   = 4'h1,
    OPC_WR   = 4'h2,
    OPC_SYNC = 4'h3,
    OPC_FLSH = 4'h4,
    OPC_LOCK = 4'h5,
    OPC_UNLK = 4'h6,
    OPC_POLL = 4'h7,
    OPC_END  = 4'h8
  } my_opc_t;

  localparam my_opc_t PKG_OPCS[3] = '{
    opc_pkg::my_opc_t'(4'h1),
    opc_pkg::my_opc_t'(4'h3),
    opc_pkg::my_opc_t'(4'h7)
  };

  class OpcHolder;
    localparam my_opc_t ALL_OPCS[9] = '{
      OPC_NOP, OPC_RD, OPC_WR, OPC_SYNC, OPC_FLSH,
      OPC_LOCK, OPC_UNLK, OPC_POLL, OPC_END
    };

    my_opc_t off_bay_opcs[$] = ALL_OPCS;
    my_opc_t desc_arr[8:0];

    function void populate();
      my_opc_t local_q[$] = ALL_OPCS;
      desc_arr = ALL_OPCS;
      $display("CLS_LP qsz=%0d q0=%0d q8=%0d lqsz=%0d lq4=%0d d8=%0d d0=%0d",
               off_bay_opcs.size(), off_bay_opcs[0], off_bay_opcs[8],
               local_q.size(), local_q[4], desc_arr[8], desc_arr[0]);
    endfunction
  endclass
endpackage

module top;
  import opc_pkg::*;
  my_opc_t mod_q[$] = opc_pkg::PKG_OPCS;
  my_opc_t mod_arr[2:0];

  class LocalHolder;
    localparam enum logic [2:0] { L_A = 3'd1, L_B = 3'd2, L_C = 3'd5 } LOC_OPCS[3] = '{
      L_A, L_B, L_C
    };
    function int sum_local();
      logic [2:0] q[$] = LOC_OPCS;
      return int'(q[0]) + int'(q[1]) + int'(q[2]);
    endfunction
  endclass

  initial begin
    automatic OpcHolder h = new();
    automatic LocalHolder lh = new();
    h.populate();
    mod_arr = opc_pkg::PKG_OPCS;
    $display("MOD_LP mqsz=%0d mq1=%0d ma2=%0d ma0=%0d lhsum=%0d",
             mod_q.size(), mod_q[1], mod_arr[2], mod_arr[0], lh.sum_local());
  end
endmodule
)";
  // desc_arr[8:0] = ALL_OPCS -> index 8 gets ALL_OPCS[0]=0, index 0 gets ALL_OPCS[8]=8
  // mod_arr[2:0] = PKG_OPCS -> index 2 gets 1, index 0 gets 7
  // lhsum = 1 + 2 + 5 = 8
  const std::string out = RunSv(kSv, "item5_const_arr.sv");
  EXPECT_NE(out.find("CLS_LP qsz=9 q0=0 q8=8 lqsz=9 lq4=4 d8=0 d0=8"), std::string::npos) << out;
  EXPECT_NE(out.find("MOD_LP mqsz=3 mq1=3 ma2=1 ma0=7 lhsum=8"), std::string::npos) << out;
}

// =============================================================================
// Item 6: `foreach` `solve arr[j] before other[j]` (1D, 2D, class-body & inline)
// =============================================================================

TEST(Remaining7PatternsTest, Item6ForeachSolveOrderExpressions1D2DAndInline) {
  constexpr std::string_view kSv = R"(
class OrderTx;
  rand bit [3:0] arr[4];
  rand bit [3:0] other[4];
  rand bit [3:0] m[2][2];
  rand bit [3:0] n[2][2];

  constraint c_order_1d {
    foreach (arr[j]) {
      solve arr[j] before other[j];
      arr[j] inside {[4'd1:4'd5]};
      other[j] == arr[j] + 4'd2;
    }
  }

  constraint c_order_2d {
    foreach (m[i, j]) {
      solve m[i][j] before n[i][j];
      m[i][j] inside {[4'd0:4'd3]};
      n[i][j] == m[i][j] + 4'd1;
    }
  }
endclass

module top;
  initial begin
    automatic OrderTx tx = new();
    int ok1, ok2;
    automatic int good = 1;
    ok1 = tx.randomize();
    for (int j = 0; j < 4; j++) begin
      if (tx.other[j] != tx.arr[j] + 4'd2) good = 0;
    end
    for (int i = 0; i < 2; i++) begin
      for (int j = 0; j < 2; j++) begin
        if (tx.n[i][j] != tx.m[i][j] + 4'd1) good = 0;
      end
    end
    ok2 = tx.randomize() with {
      foreach (arr[k]) {
        solve this.arr[k] before this.other[k];
        arr[k] == 4'd3;
      }
    };
    if (tx.other[0] != 4'd5 || tx.other[3] != 4'd5) good = 0;
    $display("SOLVE ok1=%0d ok2=%0d good=%0d", ok1, ok2, good);
  end
endmodule
)";
  const std::string out = RunSv(kSv, "item6_solve_order.sv", /*enable_crv=*/true);
  EXPECT_NE(out.find("SOLVE ok1=1 ok2=1 good=1"), std::string::npos) << out;
}

// =============================================================================
// Item 7: Chained pure package function calls (with `export` re-export) inside
//         inline `randomize() with` constraints under caller local shadowing
// =============================================================================

TEST(Remaining7PatternsTest, Item7ChainedPurePkgFunctionsInInlineRandomizeWith) {
  constexpr std::string_view kSv = R"(
package leaf_math_pkg;
  localparam int SHIFT_AMT = 3;
  function automatic bit [7:0] reexported_inner_fn(bit [7:0] x);
    bit [7:0] tmp = 8'h00;
    tmp[3:0] = x[3:0] + 4'd1;
    tmp[7:4] = x[7:4];
    return tmp + bit'(SHIFT_AMT);
  endfunction
endpackage

package shared_pkg;
  import leaf_math_pkg::*;
  export leaf_math_pkg::*;
  localparam int COL_BIAS = 10;

  function automatic bit [7:0] outer_fn(bit [7:0] row);
    bit [7:0] mid;
    bit [3:0] hi;
    bit [3:0] lo;
    byte signed sval = -8'sd1;
    mid = reexported_inner_fn(row);
    // Narrow 4-bit RHS assigned to 8-bit concat LHS: hi must zero-fill to 4'd0, lo gets 4'd5.
    {hi, lo} = 4'd5;
    // Signed bit-slice update must preserve signedness (`sval` becomes 8'hF2 = -14; sval < 0).
    sval[3:0] = 4'h2;
    return mid + COL_BIAS[7:0] + {hi, lo} + ((sval < 0) ? 8'd0 : 8'd100);
  endfunction
endpackage

class GridTx;
  rand bit [7:0] row;
  rand bit [7:0] col;
endclass

class GridSeq;
  task body();
    // Caller locals intentionally collide with package constant names (`COL_BIAS`, `SHIFT_AMT`)!
    int COL_BIAS = 999;
    int SHIFT_AMT = 888;
    GridTx tr = new();
    int ok;
    ok = tr.randomize() with {
      row == 8'h24;
      col == shared_pkg::outer_fn(row);
    };
    // inner(8'h24): tmp[3:0]=5, tmp[7:4]=2 -> 8'h25; + bit'(3)=1 -> 8'h26 (38)
    // + COL_BIAS(10) -> 48 + {0,5}(5) -> 53 (8'h35) + (sval < 0 ? 0 : 100) -> 8'h35
    $display("CHAIN ok=%0d row=%0h col=%0h locals=%0d,%0d",
             ok, tr.row, tr.col, COL_BIAS, SHIFT_AMT);
  endtask
endclass

module top;
  initial begin
    automatic GridSeq seq = new();
    seq.body();
  end
endmodule
)";
  const std::string out = RunSv(kSv, "item7_chained_pure_fn.sv", /*enable_crv=*/true);
  EXPECT_NE(out.find("CHAIN ok=1 row=24 col=35 locals=999,888"), std::string::npos) << out;

  // Guard check 1: multi-dimensional packed array element LHS (`arr[1] = 4'hB`) in a pure CRV
  // helper MUST NOT silently perform a 1-bit update (returning wrong 8'h02 instead of 8'hB0).
  constexpr std::string_view kMultiDimPackedLhsSv = R"(
package md_pkg;
  function automatic bit [7:0] md_update(bit [3:0] v);
    bit [1:0][3:0] arr = 8'h00;
    arr[1] = v;
    return arr;
  endfunction
endpackage

class MdTx;
  rand bit [3:0] v;
  rand bit [7:0] out;
endclass

module top;
  initial begin
    automatic MdTx t = new();
    int ok;
    ok = t.randomize() with {
      v == 4'hB;
      out == md_pkg::md_update(v);
    };
    $display("MD ok=%0d out=%0h", ok, t.out);
  end
endmodule
)";
  {
    frontend::CompileOptions copts;
    copts.features.enable_crv = true;
    auto compiled = frontend::CompileStringWithDiagnostics(
        "item7_md_packed_lhs.sv", std::string(kMultiDimPackedLhsSv), copts);
    if (!compiled.diagnostics.HasErrors() && compiled.design.has_value()) {
      // Must NOT silently lower to a 1-bit update (out=2) or drop the write (out=0).
      sim::Kernel kernel(*compiled.design);
#ifdef SVPP_HAS_CRAVE
      auto solver = crave_adapter::CreateCraveSolver();
      kernel.SetConstraintSolver(solver.get());
#endif
      auto res = kernel.Run();
      ASSERT_TRUE(res.has_value());
      EXPECT_NE(res->stdout_text.find("MD ok=1 out=b0"), std::string::npos) << res->stdout_text;
    }
  }

  // Guard check 2: ascending slice `tmp[0:3] = 4'h5` on descending `bit [7:0] tmp` in a pure CRV
  // helper MUST NOT silently swap bounds to `tmp[3:0] = 4'h5`.
  constexpr std::string_view kAscSliceLhsSv = R"(
package asc_pkg;
  function automatic bit [7:0] bad_slice(bit [3:0] v);
    bit [7:0] tmp = 8'h00;
    tmp[0:3] = v;
    return tmp;
  endfunction
endpackage

class AscTx;
  rand bit [3:0] v;
  rand bit [7:0] out;
endclass

module top;
  initial begin
    automatic AscTx t = new();
    int ok;
    ok = t.randomize() with {
      v == 4'h5;
      out == asc_pkg::bad_slice(v);
    };
    $display("ASC ok=%0d out=%0h", ok, t.out);
  end
endmodule
)";
  {
    frontend::CompileOptions copts;
    copts.features.enable_crv = true;
    auto compiled = frontend::CompileStringWithDiagnostics("item7_asc_slice_lhs.sv",
                                                           std::string(kAscSliceLhsSv), copts);
    if (!compiled.diagnostics.HasErrors() && compiled.design.has_value()) {
      sim::Kernel kernel(*compiled.design);
#ifdef SVPP_HAS_CRAVE
      auto solver = crave_adapter::CreateCraveSolver();
      kernel.SetConstraintSolver(solver.get());
#endif
      auto res = kernel.Run();
      ASSERT_TRUE(res.has_value());
      EXPECT_EQ(res->stdout_text.find("out=5"), std::string::npos) << res->stdout_text;
    }
  }
}

}  // namespace
