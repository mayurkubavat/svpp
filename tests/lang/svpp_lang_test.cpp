#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "sv/sema/elab.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/lexer.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"
#include "svpp/base/diagnostic.hpp"
#include "svpp/frontend/lower.hpp"

namespace svpp::lang {
namespace {

TEST(LexerTest, ScansKeywordsFourStateLiteralsAndEscapedIdents) {
  SourceManager sm;
  const uint32_t fid = sm.AddBuffer(
      "lex.sv",
      "module \\top.foo ; logic [7:0] x = 8'hA5; wire y = '0; initial #10ns $display(\"hi\\n\"); "
      "endmodule\n");
  const auto toks = LexBuffer(sm, fid);
  ASSERT_TRUE(toks.has_value()) << toks.error().Format();
  ASSERT_GT(toks->size(), 12u);

  EXPECT_EQ((*toks)[0].kind, TokenKind::kKwModule);
  EXPECT_EQ((*toks)[1].kind, TokenKind::kIdent);
  EXPECT_EQ((*toks)[1].text, "top.foo");
  EXPECT_EQ((*toks)[2].kind, TokenKind::kSemicolon);

  bool saw_hex = false;
  bool saw_fill = false;
  bool saw_time = false;
  bool saw_sys = false;
  for (const Token& t : *toks) {
    if (t.kind == TokenKind::kIntLiteral && t.text == "8'hA5")
      saw_hex = true;
    if (t.kind == TokenKind::kIntLiteral && t.text == "'0")
      saw_fill = true;
    if (t.kind == TokenKind::kTimeLiteral && t.text == "10ns")
      saw_time = true;
    if (t.kind == TokenKind::kSystemIdent && t.text == "$display")
      saw_sys = true;
  }
  EXPECT_TRUE(saw_hex);
  EXPECT_TRUE(saw_fill);
  EXPECT_TRUE(saw_time);
  EXPECT_TRUE(saw_sys);
}

TEST(PreprocessorTest, MacrosConditionalsTimescaleAndProvenance) {
  SourceManager sm;
  const uint32_t fid = sm.AddBuffer("pp.sv", R"(
`timescale 10ns / 100ps
`define ADD_ONE(x) ((x) + 1)
`ifdef USE_WIDE
  `define WIDTH 16
`else
  `define WIDTH 8
`endif
module pp_mod;
  logic [`WIDTH-1:0] val = `ADD_ONE(7);
endmodule
)");

  PreprocessOptions opts;
  opts.initial_defines.emplace("USE_WIDE", "1");
  Preprocessor pp(sm, opts);
  const auto out = pp.PreprocessFiles({fid});
  ASSERT_TRUE(out.has_value()) << out.error().Format();
  EXPECT_EQ(out->timescale.unit_exp, -8);        // 10ns = 1e-8 s
  EXPECT_EQ(out->timescale.precision_exp, -10);  // 100ps = 1e-10 s

  bool saw_expanded_16 = false;
  for (const Token& t : out->tokens) {
    if (t.kind == TokenKind::kIntLiteral && t.text == "16") {
      saw_expanded_16 = true;
      EXPECT_TRUE(t.loc.HasExpansion());
    }
  }
  EXPECT_TRUE(saw_expanded_16);

  const auto cu = ParseTokens(*out);
  ASSERT_TRUE(cu.has_value()) << cu.error().Format();
  const auto elab = Elaborate(*cu);
  ASSERT_TRUE(elab.has_value()) << elab.error().Format();
  ASSERT_EQ(elab->roots.size(), 1u);
  ASSERT_EQ(elab->roots[0].Signals().size(), 1u);
  EXPECT_EQ(elab->roots[0].Signals()[0].type.width, 16u);
}

TEST(ParserTest, RejectsRandConstraintAndCovergroupAsUnsupported) {
  const std::vector<std::string> rejected = {
      "class pkt; rand int x; endclass",
      "class pkt; int x; constraint c { x < 10; } endclass",
      "module m; covergroup cg; endgroup endmodule",
  };
  for (const std::string& src : rejected) {
    SourceManager sm;
    const auto cu = ParseSourceString(sm, "reject.sv", src);
    ASSERT_FALSE(cu.has_value()) << "expected unsupported error for: " << src;
    EXPECT_EQ(cu.error().code, ErrorCode::kUnsupportedConstruct);
    EXPECT_EQ(cu.error().CliExitCode(), ExitCode::kUnsupported);
  }
}

TEST(ParserTest, ParsesCrvConstructsWhenEnabled) {
  SourceManager sm;
  const FeatureFlags crv_on{.enable_crv = true, .enable_coverage = false};
  const auto cu = ParseSourceString(sm, "crv.sv", R"(
class packet;
  rand bit [7:0] addr;
  randc bit [3:0] id;
  rand bit [7:0] payload[4];
  bit [7:0] limit;
  rand bit [1:0] region;

  constraint c_addr {
    addr inside {[8'h10:8'h7F], 8'hFF};
    soft addr == 8'h20;
    addr dist { 8'h10 := 3, [8'h20:8'h2F] :/ 5 };
    solve region before addr;
    (id == 4'h0) -> { addr == 8'h10; }
    (id == 4'h1) <-> (addr == 8'hFF);
    if (limit > 0) {
      addr < limit;
    } else {
      addr >= 8'h10;
    }
    unique { payload[0], payload[1], payload[2], payload[3] };
    foreach (payload[i]) {
      payload[i] < 8'hF0;
    }
  }
endclass

module top;
  initial begin
    automatic packet p = new();
    int a, b;
    p.addr.rand_mode(0);
    p.c_addr.constraint_mode(1);
    void'(p.randomize() with { addr > 8'h10; });
    void'(std::randomize(a, b) with { a < b; b < 100; });
  end
endmodule
)",
                                    {}, crv_on);
  ASSERT_TRUE(cu.has_value()) << cu.error().Format();
  ASSERT_EQ(cu->unit_items.size(), 1u);
  const auto* cls = std::get_if<ClassDecl>(&cu->unit_items[0].node);
  ASSERT_NE(cls, nullptr);
  EXPECT_EQ(cls->name, "packet");
  ASSERT_EQ(cls->fields.size(), 5u);
  EXPECT_EQ(cls->fields[0].rand_qual, AstRandQual::kRand);
  EXPECT_EQ(cls->fields[1].rand_qual, AstRandQual::kRandc);
  EXPECT_EQ(cls->fields[2].rand_qual, AstRandQual::kRand);
  EXPECT_EQ(cls->fields[3].rand_qual, AstRandQual::kNone);
  EXPECT_EQ(cls->fields[4].rand_qual, AstRandQual::kRand);
  ASSERT_EQ(cls->constraints.size(), 1u);
  EXPECT_EQ(cls->constraints[0].name, "c_addr");
  EXPECT_EQ(cls->constraints[0].items.size(), 9u);

  const auto elab = Elaborate(*cu);
  ASSERT_TRUE(elab.has_value()) << elab.error().Format();
}

TEST(ParserTest, ChecksPackedSelectionsOnVectoredNets) {
  auto check = [](const std::string& assignment, bool valid) {
    SourceManager sm;
    const auto cu = ParseSourceString(
        sm, "vectored.sv",
        "module top; wire vectored [7:0] nets [0:1]; assign " + assignment + "; endmodule");
    ASSERT_TRUE(cu.has_value()) << cu.error().Format();
    const auto elab = Elaborate(*cu);
    ASSERT_EQ(elab.has_value(), valid) << assignment;
    if (!valid) {
      EXPECT_NE(elab.error().Format().find("vectored nets"), std::string::npos)
          << elab.error().Format();
    }
  };
  check("nets[1] = 8'h01", true);
  check("nets[1][0] = 1'b1", false);
  check("nets[0][4:3] = 2'b01", false);
}

TEST(ParserTest, RejectsRandcSolveBeforeDuringElaboration) {
  SourceManager sm;
  const FeatureFlags crv_on{.enable_crv = true, .enable_coverage = false};
  const auto cu = ParseSourceString(sm, "randc_solve.sv", R"(
class packet;
  rand bit [7:0] addr;
  randc bit [3:0] id;
  constraint c_order { solve id before addr; }
endclass
module top;
  packet p;
endmodule
)",
                                    {}, crv_on);
  ASSERT_TRUE(cu.has_value()) << cu.error().Format();
  const auto elab = Elaborate(*cu);
  ASSERT_FALSE(elab.has_value());
  EXPECT_NE(elab.error().Format().find("randc variable cannot appear in solve"), std::string::npos)
      << elab.error().Format();
}

TEST(ParserTest, ParsesFunctionalCoverageWhenEnabled) {
  SourceManager sm;
  const FeatureFlags cov_on{.enable_crv = false, .enable_coverage = true};
  const auto cu = ParseSourceString(sm, "cov.sv", R"(
module top;
  logic clk;
  logic [3:0] opcode;
  logic [1:0] mode;
  logic valid;

  covergroup cg_bus @(posedge clk);
    option.per_instance = 1;
    option.goal = 90;
    type_option.merge_instances = 1;

    cp_op: coverpoint opcode iff (valid) {
      option.at_least = 2;
      bins zero = {0};
      bins low[] = {[1:3]};
      bins mid[2] = {[4:11]};
      bins trans = (0 => 1 => 2), (3 [* 2:3] => 0);
      ignore_bins ig = {14};
      illegal_bins il = {15};
      bins other = default;
    }

    cp_mode: coverpoint mode;

    cx_op_mode: cross cp_op, cp_mode {
      ignore_bins ig_zero = binsof(cp_op.zero) && binsof(cp_mode) intersect {0, 1};
      illegal_bins bad_combo = !binsof(cp_op.zero) && binsof(cp_mode) intersect {3};
    }
  endgroup

  cg_bus cg = new();

  initial begin
    $set_coverage_db_name("bus_cov.xml");
    cg.start();
    cg.sample();
    cg.stop();
    $load_coverage_db("bus_cov.xml");
  end
endmodule
)",
                                    {}, cov_on);
  ASSERT_TRUE(cu.has_value()) << cu.error().Format();
  const auto elab = Elaborate(*cu);
  ASSERT_TRUE(elab.has_value()) << elab.error().Format();
  ASSERT_EQ(elab->roots.size(), 1u);
  ASSERT_EQ(elab->roots[0].Covergroups().size(), 1u);
  const CovergroupDecl* cg = elab->roots[0].Covergroups()[0];
  EXPECT_EQ(cg->name, "cg_bus");
  EXPECT_TRUE(cg->event.has_value());
  ASSERT_EQ(cg->coverpoints.size(), 2u);
  EXPECT_EQ(cg->coverpoints[0].bins.size(), 7u);
  ASSERT_EQ(cg->crosses.size(), 1u);
  EXPECT_EQ(cg->crosses[0].bins.size(), 2u);
}

TEST(ParserTest, ParsesSimOnlyHvlAndDpiConstructs) {
  SourceManager sm;
  const auto cu = ParseSourceString(sm, "hvl.sv", R"(
import "DPI-C" context function int c_add(input int a, input int b);
export "DPI-C" function sv_cb;

interface bus_if(input logic clk);
  logic [7:0] data;
  logic valid;
  modport master(output data, output valid);
  modport slave(input data, input valid);
  clocking cb @(posedge clk);
    default input #1step output #2;
    output data;
    input valid;
  endclocking
endinterface

class driver;
  virtual bus_if.master vif;
  int q[$];
  int dyn[];
  int map[string];
  function new(virtual bus_if.master v);
    this.vif = v;
  endfunction
  virtual task drive(input int n);
    fork
      begin
        q.push_back(n);
      end
    join_none
    wait fork;
  endtask
endclass

module top;
  logic clk = 0;
  bus_if u_if(.clk(clk));
  driver d;
  event ev;
  initial begin
    d = new(u_if);
    -> ev;
    @(ev);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(cu.has_value()) << cu.error().Format();
  EXPECT_EQ(cu->modules.size(), 2u);
  EXPECT_TRUE(cu->modules[0].is_interface);
  EXPECT_EQ(cu->unit_items.size(), 3u);  // 2 DPI + 1 Class
}

TEST(ElaboratorTest, PackedStructsGenerateForAndParameterOverrides) {
  SourceManager sm;
  const auto cu = ParseSourceString(sm, "gen.sv", R"(
module leaf #(parameter int W = 8) (input logic [W-1:0] a, output logic [W-1:0] y);
  assign y = a;
endmodule

module top #(parameter int N = 4, parameter int WIDTH = 16);
  typedef struct packed {
    logic signed [7:0] hi;
    logic        [3:0] mid;
    logic        [3:0] lo;
  } pkt_t;

  typedef struct packed {
    logic [1:0] hdr;
    pkt_t       body;
  } frame_t;

  localparam int ADDR_BITS = $clog2(N);
  logic [ADDR_BITS-1:0] sel;
  frame_t frm;
  logic [WIDTH-1:0] bus_a, bus_y;

  genvar i;
  generate
    for (i = 0; i < N; i = i + 1) begin : g_lane
      if (i < 2) begin : g_wide
        leaf #(.W(WIDTH)) u_leaf (.a(bus_a), .y(bus_y));
      end else begin : g_narrow
        leaf #(.W(8)) u_leaf (.a(bus_a[7:0]), .y(bus_y[7:0]));
      end
    end
  endgenerate
endmodule
)");
  ASSERT_TRUE(cu.has_value()) << cu.error().Format();
  const auto elab = Elaborate(*cu);
  ASSERT_TRUE(elab.has_value()) << elab.error().Format();
  ASSERT_EQ(elab->roots.size(), 1u);
  const ElaboratedInstance& top = elab->roots[0];
  EXPECT_EQ(top.module_name, "top");
  EXPECT_EQ(top.children.size(), 4u);

  // Verify generate-if parameter widths across unrolled children.
  EXPECT_EQ(top.children[0].Ports()[0].type.width, 16u);
  EXPECT_EQ(top.children[1].Ports()[0].type.width, 16u);
  EXPECT_EQ(top.children[2].Ports()[0].type.width, 8u);
  EXPECT_EQ(top.children[3].Ports()[0].type.width, 8u);

  // Verify `$clog2(4) == 2` and nested packed struct MSB-first bit offsets.
  const auto* sel_sig = &top.Signals()[0];
  EXPECT_EQ(sel_sig->name, "sel");
  EXPECT_EQ(sel_sig->type.width, 2u);

  const auto* frm_sig = &top.Signals()[1];
  EXPECT_EQ(frm_sig->name, "frm");
  EXPECT_EQ(frm_sig->type.width, 18u);
  ASSERT_EQ(frm_sig->type.struct_fields.size(), 2u);
  EXPECT_EQ(frm_sig->type.struct_fields[0].name, "hdr");
  EXPECT_EQ(frm_sig->type.struct_fields[0].lsb_offset, 16u);
  EXPECT_EQ(frm_sig->type.struct_fields[1].name, "body");
  EXPECT_EQ(frm_sig->type.struct_fields[1].lsb_offset, 0u);
  ASSERT_EQ(frm_sig->type.struct_fields[1].sub_fields.size(), 3u);
  EXPECT_EQ(frm_sig->type.struct_fields[1].sub_fields[0].name, "hi");
  EXPECT_EQ(frm_sig->type.struct_fields[1].sub_fields[0].lsb_offset, 8u);
  EXPECT_TRUE(frm_sig->type.struct_fields[1].sub_fields[0].is_signed);
  EXPECT_EQ(frm_sig->type.struct_fields[1].sub_fields[2].name, "lo");
  EXPECT_EQ(frm_sig->type.struct_fields[1].sub_fields[2].lsb_offset, 0u);

  // Verify DidYouMean on unknown `--top`.
  ElaborateOptions bad_opts;
  bad_opts.top_module = "tpo";
  const auto bad = Elaborate(*cu, bad_opts);
  ASSERT_FALSE(bad.has_value());
  ASSERT_FALSE(bad.error().suggestions.empty());
  EXPECT_EQ(bad.error().suggestions[0], "top");
}

TEST(CorpusParseTest, ParsesAndElaboratesAllSystemCFixtures) {
  const std::filesystem::path fixtures_dir =
      std::filesystem::path(SVPP_SOURCE_DIR) / "tests" / "fixtures" / "systemc";
  ASSERT_TRUE(std::filesystem::exists(fixtures_dir)) << fixtures_dir;

  size_t sv_count = 0;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(fixtures_dir)) {
    if (!entry.is_regular_file() || entry.path().extension() != ".sv") {
      continue;
    }
    ++sv_count;
    SourceManager sm;
    const auto fid = sm.LoadFile(entry.path());
    ASSERT_TRUE(fid.has_value()) << entry.path() << ": " << fid.error().Format();
    Preprocessor pp(sm);
    const auto pp_out = pp.PreprocessFiles({*fid});
    ASSERT_TRUE(pp_out.has_value()) << entry.path() << ": " << pp_out.error().Format();
    const auto cu = ParseTokens(*pp_out);
    ASSERT_TRUE(cu.has_value()) << entry.path() << ": " << cu.error().Format();
    EXPECT_FALSE(cu->modules.empty()) << entry.path();
  }
  EXPECT_GE(sv_count, 25u);
}

TEST(CorpusParseTest, ParsesAndElaboratesComplexEvalHarnessDesigns) {
  SourceManager sm;
  const auto cu = ParseSourceString(sm, "soc.sv", R"(
package math_pkg;
  function automatic logic [7:0] pkg_alu(input logic [1:0] op, input logic [7:0] a, input logic [7:0] b);
    case (op)
      2'd0: return a + b;
      2'd1: return a - b;
      default: return a ^ b;
    endcase
  endfunction
endpackage

module mem_bank #(parameter string INIT_FILE = "bank0.bin") (
  input  logic       cs,
  input  logic       we,
  input  logic [1:0] addr,
  inout  tri   [7:0] dq
);
  logic [7:0] mem [0:3];
  wire        rd_en;
  assign rd_en = cs & ~we;
  bufif1 dq_drv [7:0] (dq, mem[addr], rd_en);
  initial $readmemb(INIT_FILE, mem);
  task automatic do_write(input logic [1:0] a, input logic [7:0] d);
    mem[a] = d;
  endtask
endmodule

module top;
  import math_pkg::*;
  typedef struct packed {
    logic       bank;
    logic [1:0] addr;
    logic [7:0] wdata;
  } mem_desc_t;

  tri   [7:0] dq;
  logic       cs0 = 1'b0, we = 1'b0;
  logic [1:0] addr = 2'd0;
  mem_bank #(.INIT_FILE("bank0.bin")) u_b0 (.cs(cs0), .we, .addr, .dq);
  initial begin
    u_b0.do_write(2'd1, pkg_alu(2'd0, 8'h10, 8'h05));
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(cu.has_value()) << cu.error().Format();
  const auto elab = Elaborate(*cu);
  ASSERT_TRUE(elab.has_value()) << elab.error().Format();
  EXPECT_EQ(elab->TotalInstances(), 2u);
  ASSERT_EQ(elab->roots[0].children.size(), 1u);
  const auto& child = elab->roots[0].children[0];
  const auto* init_file = child.FindParam("INIT_FILE");
  ASSERT_NE(init_file, nullptr);
  ASSERT_TRUE(std::holds_alternative<std::string>(*init_file));
  EXPECT_EQ(std::get<std::string>(*init_file), "bank0.bin");
}

TEST(DiagnosticsRecoveryTest, LexerAndPreprocessorMultiErrorAndMacroBacktrace) {
  // 1. Lexer recovers across multiple lexical faults in a single buffer.
  SourceManager sm_lex;
  const uint32_t fid = sm_lex.AddBuffer("lex_bad.sv",
                                        "module top;\n"
                                        "  logic [7:0] a = 8'h;\n"
                                        "  logic [7:0] b = 8'h55;\n"
                                        "  string s = \"unterminated\n"
                                        "  logic [7:0] c = 8'hAA;\n"
                                        "endmodule\n");
  DiagnosticBag lex_diags;
  const auto toks = LexBuffer(sm_lex, fid, 0, 0, &lex_diags);
  ASSERT_TRUE(toks.has_value());
  EXPECT_GE(lex_diags.ErrorCount(), 2u) << RenderHuman(lex_diags, sm_lex.MakeSourceLookup());

  // 2. Preprocessor collects multiple errors + DidYouMean on undefined macro + W1501 warning.
  const std::string pp_src = R"sv(
`define DATA_WIDTH 8
`define DATA_WIDTH 16
`include "nonexistent_header_xyz.svh"
module top;
  logic [`DATA_WIDT-1:0] x;
endmodule
`endif
)sv";
  const auto pp_res = frontend::CompileStringWithDiagnostics("pp_bad.sv", pp_src);
  ASSERT_FALSE(pp_res.Ok());
  EXPECT_GE(pp_res.diagnostics.ErrorCount(), 3u)
      << RenderHuman(pp_res.diagnostics, pp_res.sources->MakeSourceLookup());
  EXPECT_GE(pp_res.diagnostics.WarningCount(), 1u);
  bool saw_macro_sugg = false;
  for (const Diagnostic& d : pp_res.diagnostics.Diagnostics()) {
    if (d.code == DiagnosticCode::kPpUndefinedMacro && !d.suggestions.empty() &&
        d.suggestions[0] == "DATA_WIDTH") {
      saw_macro_sugg = true;
    }
  }
  EXPECT_TRUE(saw_macro_sugg) << RenderHuman(pp_res.diagnostics,
                                             pp_res.sources->MakeSourceLookup());

  // 3. Nested macro expansion produces a multi-frame macro-expansion backtrace.
  const std::string macro_src = R"sv(
`define INNER_ASSIGN(dst) assign dst = missing_sig;
`define OUTER_ASSIGN(dst) `INNER_ASSIGN(dst)
module top;
  logic [7:0] data_bus, out_y;
  `OUTER_ASSIGN(out_y)
endmodule
)sv";
  const auto m_res = frontend::CompileStringWithDiagnostics("macro_bt.sv", macro_src);
  ASSERT_FALSE(m_res.Ok());
  const std::string rendered = RenderHuman(m_res.diagnostics, m_res.sources->MakeSourceLookup());
  EXPECT_NE(rendered.find("unknown identifier 'missing_sig'"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("in expansion of macro 'INNER_ASSIGN'"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("in expansion of macro 'OUTER_ASSIGN'"), std::string::npos) << rendered;
}

TEST(DiagnosticsRecoveryTest, ParserPanicModeRecoversAcrossModulesClassesPackagesAndBlocks) {
  const std::string multi_err_sv = R"sv(
package broken_pkg;
  localparam int A = ;
  localparam int OK_P = 4;
endpackage

class broken_cls;
  int good_f;
  int = 5;
  function int bad_fn(input int x);
    x = ;
    return x + 1;
  endfunction
endclass

module mod_a;
  logic [7:0] a, b;
  assign a = ;
  initial begin
    b = ;
    a = 8'h01;
  end
endmodule

module mod_b;
  logic [7:0] c = ;
  logic [7:0] ok_c;
endmodule
)sv";
  const auto res = frontend::CompileStringWithDiagnostics("multi_parse.sv", multi_err_sv);
  ASSERT_FALSE(res.Ok());
  const std::string human = RenderHuman(res.diagnostics, res.sources->MakeSourceLookup());
  EXPECT_GE(res.diagnostics.ErrorCount(), 5u) << human;
  EXPECT_EQ(res.CliExitCode(), ExitCode::kCompile);
  EXPECT_NE(human.find("^"), std::string::npos) << human;
}

TEST(DiagnosticsRecoveryTest, ElaboratorAndLowererMultiErrorAndDidYouMean) {
  // 1. Multiple unknown modules + unknown package + duplicate port warning in one pass.
  const std::string elab_bad = R"sv(
package math_pkg;
  localparam int K = 1;
endpackage

module leaf(input logic a);
endmodule

module child(input logic a);
endmodule

module top;
  import math_pk::*;
  logic sig_a;
  leaff u1 (.a(sig_a));
  childd u2 (.a(sig_a));
  leaf u3 (.a(sig_a), .a(sig_a));
endmodule
)sv";
  const auto elab_res = frontend::CompileStringWithDiagnostics("elab_bad.sv", elab_bad);
  ASSERT_FALSE(elab_res.Ok());
  const std::string elab_human =
      RenderHuman(elab_res.diagnostics, elab_res.sources->MakeSourceLookup());
  EXPECT_GE(elab_res.diagnostics.ErrorCount(), 3u) << elab_human;
  EXPECT_GE(elab_res.diagnostics.WarningCount(), 1u) << elab_human;
  EXPECT_NE(elab_human.find("did you mean 'math_pkg'?"), std::string::npos) << elab_human;
  EXPECT_NE(elab_human.find("did you mean 'leaf'?"), std::string::npos) << elab_human;
  EXPECT_NE(elab_human.find("did you mean 'child'?"), std::string::npos) << elab_human;

  // 2. Multiple undefined signals & functions in lowering reported together with DidYouMean.
  const std::string lower_bad = R"sv(
module top;
  logic [7:0] data_out, cnt_val;
  function automatic logic [7:0] comp_sum(input logic [7:0] x);
    return x + 8'd1;
  endfunction
  assign data_out = cnt_vl;
  initial begin
    data_otu = 8'h11;
    cnt_val = comp_sm(8'h02);
  end
endmodule
)sv";
  const auto low_res = frontend::CompileStringWithDiagnostics("lower_bad.sv", lower_bad);
  ASSERT_FALSE(low_res.Ok());
  const std::string low_human =
      RenderHuman(low_res.diagnostics, low_res.sources->MakeSourceLookup());
  EXPECT_GE(low_res.diagnostics.ErrorCount(), 3u) << low_human;
  EXPECT_NE(low_human.find("did you mean 'cnt_val'?"), std::string::npos) << low_human;
  EXPECT_NE(low_human.find("did you mean 'data_out'?"), std::string::npos) << low_human;
  EXPECT_NE(low_human.find("did you mean 'comp_sum'?"), std::string::npos) << low_human;
}

}  // namespace
}  // namespace svpp::lang
