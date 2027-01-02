// =============================================================================
// tests/sim/svpp_ieee_editions_test.cpp — IEEE 1800-2005 through IEEE 1800-2023
//                                         EditionPolicy, Frontend & Sim Suite
// =============================================================================

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "sv/sema/design_index.hpp"
#include "sv/sema/type_resolver.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/frontend/separate_compile.hpp"
#include "svpp/ir/ir_pack_generated.h"
#include "svpp/sim/crv_port.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

namespace {

using sv::DiagnosticCode;
using sv::DiagnosticSeverity;
using sv::sema::CallBinding;
using sv::sema::DesignIndex;
using sv::sema::Elaborate;
using sv::sema::ElaborateOptions;
using sv::sema::ScopeContext;
using sv::sema::TypeResolver;
using sv::syntax::EditionPolicy;
using sv::syntax::FeatureFlags;
using sv::syntax::IsKeywordInEdition;
using sv::syntax::LrmEdition;
using sv::syntax::LrmFeature;
using sv::syntax::ParseSourceString;
using sv::syntax::PreprocessOptions;
using sv::syntax::SourceManager;
using svpp::frontend::CompileOptions;
using svpp::frontend::CompileResult;
using svpp::sim::Kernel;

CompileResult CompileSv(std::string_view src, std::string_view filename,
                        LrmEdition edition = LrmEdition::kSv2023,
                        EditionPolicy policy = EditionPolicy::All(), bool enable_crv = false,
                        bool enable_coverage = false) {
  CompileOptions opts;
  opts.lrm_edition = edition;
  opts.edition_policy = policy;
  opts.features.enable_crv = enable_crv;
  opts.features.enable_coverage = enable_coverage;
  return svpp::frontend::CompileStringWithDiagnostics(std::string(filename), std::string(src),
                                                      opts);
}

std::string FormatDiags(const CompileResult& res) {
  std::ostringstream oss;
  for (const auto& d : res.diagnostics.Diagnostics()) {
    oss << "[" << svpp::DiagnosticCodeId(d.code) << "] " << d.message << " (L" << d.span.line
        << ")\n";
  }
  return oss.str();
}

bool HasDiagCode(const CompileResult& res, DiagnosticCode code) {
  for (const auto& d : res.diagnostics.Diagnostics()) {
    if (d.code == code) {
      return true;
    }
  }
  return false;
}

bool HasDiagCodeWithSeverity(const CompileResult& res, DiagnosticCode code,
                             DiagnosticSeverity sev) {
  for (const auto& d : res.diagnostics.Diagnostics()) {
    if (d.code == code && d.severity == sev) {
      return true;
    }
  }
  return false;
}

// =============================================================================
// 1. EditionPolicy: Disabling Older Standards, `begin_keywords`, & Feature Gates
// =============================================================================

TEST(SvppIeeeEditionsTest, EditionPolicyDisablesOlderEditionsAndBeginKeywords) {
  // Policy factory methods and surgical retirement controls.
  const EditionPolicy min2012 = EditionPolicy::MinEdition(LrmEdition::kSv2012);
  EXPECT_FALSE(min2012.IsEditionEnabled(LrmEdition::kSv2005));
  EXPECT_FALSE(min2012.IsEditionEnabled(LrmEdition::kSv2009));
  EXPECT_TRUE(min2012.IsEditionEnabled(LrmEdition::kSv2012));
  EXPECT_TRUE(min2012.IsEditionEnabled(LrmEdition::kSv2017));
  EXPECT_TRUE(min2012.IsEditionEnabled(LrmEdition::kSv2023));

  const EditionPolicy only2023 = EditionPolicy::Sv2023Only();
  EXPECT_FALSE(only2023.IsEditionEnabled(LrmEdition::kSv2005));
  EXPECT_FALSE(only2023.IsEditionEnabled(LrmEdition::kSv2009));
  EXPECT_FALSE(only2023.IsEditionEnabled(LrmEdition::kSv2012));
  EXPECT_FALSE(only2023.IsEditionEnabled(LrmEdition::kSv2017));
  EXPECT_TRUE(only2023.IsEditionEnabled(LrmEdition::kSv2023));

  EditionPolicy no2005 = EditionPolicy::All();
  no2005.Disable(LrmEdition::kSv2005);
  EXPECT_FALSE(no2005.IsEditionEnabled(LrmEdition::kSv2005));
  EXPECT_TRUE(no2005.IsEditionEnabled(LrmEdition::kSv2009));

  // Direct compile under disabled edition fails with E3017 (kElabDisabledEdition).
  {
    auto res =
        CompileSv("module m; endmodule\n", "ed_disabled_direct.sv", LrmEdition::kSv2005, min2012);
    ASSERT_FALSE(res.Ok());
    EXPECT_TRUE(HasDiagCode(res, DiagnosticCode::kElabDisabledEdition)) << FormatDiags(res);
  }

  // `begin_keywords "1800-2005"` rejected under MinEdition(kSv2012) and Disable(kSv2005).
  constexpr const char* kBegin2005Src = R"sv(
`begin_keywords "1800-2005"
module legacy_m;
  wire a;
endmodule
`end_keywords
)sv";
  {
    auto res = CompileSv(kBegin2005Src, "ed_begin_2005_min2012.sv", LrmEdition::kSv2023, min2012);
    ASSERT_FALSE(res.Ok());
    EXPECT_TRUE(HasDiagCode(res, DiagnosticCode::kElabDisabledEdition)) << FormatDiags(res);
  }
  {
    auto res = CompileSv(kBegin2005Src, "ed_begin_2005_no2005.sv", LrmEdition::kSv2023, no2005);
    ASSERT_FALSE(res.Ok());
    EXPECT_TRUE(HasDiagCode(res, DiagnosticCode::kElabDisabledEdition)) << FormatDiags(res);
  }

  // `begin_keywords "1800-2012"` rejected under Sv2023Only(), while pure 2023 compiles & runs.
  {
    constexpr const char* kBegin2012Src = R"sv(
`begin_keywords "1800-2012"
module m12; endmodule
`end_keywords
)sv";
    auto res = CompileSv(kBegin2012Src, "ed_begin_2012_only23.sv", LrmEdition::kSv2023, only2023);
    ASSERT_FALSE(res.Ok());
    EXPECT_TRUE(HasDiagCode(res, DiagnosticCode::kElabDisabledEdition)) << FormatDiags(res);
  }
  {
    constexpr const char* kOk2023 = R"sv(
module top;
  initial begin
    $display("SV2023_ONLY_OK");
    $finish;
  end
endmodule
)sv";
    auto res = CompileSv(kOk2023, "ed_sv2023_only_ok.sv", LrmEdition::kSv2023, only2023);
    ASSERT_TRUE(res.Ok()) << FormatDiags(res);
    Kernel k(*res.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "SV2023_ONLY_OK\n");
  }

  // DisableFeature(kSv2005Defparam) surgically rejects `defparam` even in IEEE 1800-2023.
  {
    constexpr const char* kDefparamSrc = R"sv(
module sub #(parameter int W = 4) ();
  initial $display("W=%0d", W);
endmodule
module top;
  sub u0();
  defparam u0.W = 8;
endmodule
)sv";
    auto ok =
        CompileSv(kDefparamSrc, "ed_defparam_ok.sv", LrmEdition::kSv2023, EditionPolicy::All());
    ASSERT_TRUE(ok.Ok()) << FormatDiags(ok);

    EditionPolicy no_defparam = EditionPolicy::All();
    no_defparam.DisableFeature(LrmFeature::kSv2005Defparam);
    auto rej = CompileSv(kDefparamSrc, "ed_defparam_rej.sv", LrmEdition::kSv2023, no_defparam);
    ASSERT_FALSE(rej.Ok()) << "expected DisableFeature(kSv2005Defparam) to reject defparam";
  }
}

// =============================================================================
// 2. IEEE 1800-2005: Keyword Isolation, `alias`, `extern module`,
//    `default_nettype none`, & `local`/`protected` Access Control
// =============================================================================

TEST(SvppIeeeEditionsTest, Sv2005KeywordIsolationAliasExternAndDefaultNettype) {
  // Keyword table verification for IEEE 1800-2005.
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2005, "checker"));
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2005, "let"));
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2005, "unique0"));
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2005, "nettype"));
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2005, "soft"));

  // Under 1800-2005, `checker`, `let`, `unique0`, `nettype`, `soft` are legal identifiers.
  {
    constexpr const char* kKw2005Src = R"sv(
`begin_keywords "1800-2005"
module top;
  int checker;
  int let;
  int unique0;
  int nettype;
  int soft;
  initial begin
    checker = 1;
    let = 2;
    unique0 = 3;
    nettype = 4;
    soft = 5;
    $display("KW2005=%0d", checker + let + unique0 + nettype + soft);
    $finish;
  end
endmodule
`end_keywords
)sv";
    auto res = CompileSv(kKw2005Src, "sv2005_kw_iso.sv", LrmEdition::kSv2005);
    ASSERT_TRUE(res.Ok()) << FormatDiags(res);
    Kernel k(*res.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "KW2005=15\n");
  }

  // `extern module` + net `alias` under IEEE 1800-2005 (compile/elab + simulation).
  {
    constexpr const char* kAliasExternSrc = R"sv(
extern module sub_elem #(parameter int W = 8) (
  input  logic [W-1:0] a,
  output logic [W-1:0] y
);
extern interface bus_proto;
extern program tb_proto;

module sub_elem #(parameter int W = 8) (
  input  logic [W-1:0] a,
  output logic [W-1:0] y
);
  assign y = a + 8'd1;
endmodule

module top;
  wire [7:0] w0, w1, w2;
  wire [7:0] out_y;
  alias w0 = w1 = w2;
  assign w0 = 8'd41;
  sub_elem #(.W(8)) u_sub (.a(w0), .y(out_y));
  initial begin
    #1;
    $display("EXTERN_SUB=%0d", out_y);
    $finish;
  end
endmodule
)sv";
    auto res = CompileSv(kAliasExternSrc, "sv2005_alias_extern.sv", LrmEdition::kSv2005);
    ASSERT_TRUE(res.Ok()) << FormatDiags(res);
    Kernel k(*res.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "EXTERN_SUB=42\n");
  }

  // `default_nettype none`: explicit wires succeed; undeclared net fails with E3018.
  {
    constexpr const char* kDntOk = R"sv(
`default_nettype none
module leaf(input wire a, output wire y);
  assign y = a;
endmodule
module top;
  wire in_w;
  wire out_w;
  assign in_w = 1'b1;
  leaf u0(.a(in_w), .y(out_w));
  initial begin
    #1;
    $display("DNT=%0b", out_w);
    $finish;
  end
endmodule
)sv";
    auto ok = CompileSv(kDntOk, "sv2005_dnt_ok.sv", LrmEdition::kSv2005);
    ASSERT_TRUE(ok.Ok()) << FormatDiags(ok);
    Kernel k(*ok.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "DNT=1\n");

    constexpr const char* kDntBad = R"sv(
`default_nettype none
module top(input wire a);
  assign undeclared_net = a;
endmodule
)sv";
    auto bad = CompileSv(kDntBad, "sv2005_dnt_bad.sv", LrmEdition::kSv2005);
    ASSERT_FALSE(bad.Ok());
    EXPECT_TRUE(HasDiagCode(bad, DiagnosticCode::kElabDefaultNettypeNone)) << FormatDiags(bad);
  }

  // `local` / `protected` class member access control (IEEE 1800 §8.18, E3020).
  {
    constexpr const char* kAccOk = R"sv(
package acc_ok_pkg;
  class Base;
    local int priv_val;
    protected int prot_val;
    int pub_val;
    function new();
      priv_val = 10;
      prot_val = 20;
      pub_val = 30;
    endfunction
    local function int priv_fn();
      return priv_val;
    endfunction
    protected function int prot_fn();
      return prot_val;
    endfunction
    function int read_priv();
      return this.priv_val + priv_fn();
    endfunction
  endclass

  class Derived extends Base;
    function new();
      super.new();
    endfunction
    function int read_prot();
      return this.prot_val + this.prot_fn() + pub_val;
    endfunction
  endclass
endpackage

module top;
  import acc_ok_pkg::*;
  initial begin
    automatic Derived d = new();
    $display("ACC=%0d,%0d", d.read_priv(), d.read_prot());
    $finish;
  end
endmodule
)sv";
    auto ok = CompileSv(kAccOk, "sv2005_acc_ok.sv", LrmEdition::kSv2005);
    ASSERT_TRUE(ok.Ok()) << FormatDiags(ok);
    Kernel k(*ok.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "ACC=20,70\n");

    constexpr const char* kAccBadLocal = R"sv(
package acc_bad_local_pkg;
  class Vault;
    local int secret;
  endclass
endpackage
module top;
  import acc_bad_local_pkg::*;
  initial begin
    automatic Vault v = new();
    $display("%0d", v.secret);
  end
endmodule
)sv";
    auto bad_l = CompileSv(kAccBadLocal, "sv2005_acc_bad_local.sv", LrmEdition::kSv2005);
    ASSERT_FALSE(bad_l.Ok());
    EXPECT_TRUE(HasDiagCode(bad_l, DiagnosticCode::kElabAccessViolation)) << FormatDiags(bad_l);

    constexpr const char* kAccBadProt = R"sv(
package acc_bad_prot_pkg;
  class Owner;
    protected int guard_val;
  endclass
  class Outsider;
    function int steal(Owner o);
      return o.guard_val;
    endfunction
  endclass
endpackage
module top; endmodule
)sv";
    auto bad_p = CompileSv(kAccBadProt, "sv2005_acc_bad_prot.sv", LrmEdition::kSv2005);
    ASSERT_FALSE(bad_p.Ok());
    EXPECT_TRUE(HasDiagCode(bad_p, DiagnosticCode::kElabAccessViolation)) << FormatDiags(bad_p);
  }
}

// =============================================================================
// 3. IEEE 1800-2009: Keyword Isolation, `package export`, `unique0`, `let`,
//    `checker`, `default disable iff`, & SVA Formal Arguments
// =============================================================================

TEST(SvppIeeeEditionsTest, Sv2009CheckerLetUnique0PackageExportAndSvaFormals) {
  // Keyword isolation: 2009 keywords active; 2012 keywords (`nettype`, `implements`, `soft`)
  // remain legal identifiers under IEEE 1800-2009.
  EXPECT_TRUE(IsKeywordInEdition(LrmEdition::kSv2009, "checker"));
  EXPECT_TRUE(IsKeywordInEdition(LrmEdition::kSv2009, "let"));
  EXPECT_TRUE(IsKeywordInEdition(LrmEdition::kSv2009, "unique0"));
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2009, "nettype"));
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2009, "implements"));
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2009, "soft"));

  {
    constexpr const char* kKw2009Iso = R"sv(
module top;
  int nettype;
  int implements;
  int soft;
  initial begin
    nettype = 7;
    implements = 8;
    soft = 9;
    $display("KW2009=%0d", nettype + implements + soft);
    $finish;
  end
endmodule
)sv";
    auto res = CompileSv(kKw2009Iso, "sv2009_kw_iso.sv", LrmEdition::kSv2009);
    ASSERT_TRUE(res.Ok()) << FormatDiags(res);
    Kernel k(*res.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "KW2009=24\n");
  }

  // `package export`, `unique0`, `let`, `checker`, `default disable iff`, and SVA formals.
  {
    constexpr const char* kSv2009Src = R"sv(
package p_base;
  localparam int BASE_W = 12;
  typedef logic [BASE_W-1:0] word_t;
  function automatic int twice(int v);
    return v * 2;
  endfunction
endpackage

package p_reexp;
  import p_base::*;
  export p_base::BASE_W;
  export p_base::word_t;
  export p_base::twice;
endpackage

package p_star;
  import p_base::*;
  export *::*;
endpackage

checker chk_basic(input logic clk_i, input logic sig_i);
  assert property (@(posedge clk_i) sig_i == sig_i);
endchecker

module top;
  import p_reexp::*;
  localparam int W_CHECK = BASE_W;
  localparam int TW_CHECK = twice(5);
  word_t bus_data;

  logic clk = 1'b0;
  logic rst = 1'b0;
  logic req = 1'b1;
  logic ack = 1'b0;
  logic y;

  let add1(x) = x + 1;
  default disable iff (rst);

  chk_basic u_chk(.clk_i(clk), .sig_i(req));

  sequence s_handshake(local input logic a, event ev = posedge clk, untyped b = ack);
    @(ev) a ##1 b;
  endsequence

  property p_check(sequence s_in, property p_in = req, logic clk_arg = $inferred_clock,
                   logic dis_arg = $inferred_disable);
    @(posedge clk_arg) disable iff (dis_arg) s_in |-> p_in;
  endproperty

  always_comb begin
    unique0 if (req) y = 1'b1;
    else if (ack) y = 1'b0;
    else y = 1'b0;
  end

  initial begin
    #1;
    $display("SV2009=%0d,%0d,%0b", W_CHECK, TW_CHECK, y);
    $finish;
  end
endmodule
)sv";
    auto res = CompileSv(kSv2009Src, "sv2009_features.sv", LrmEdition::kSv2009);
    ASSERT_TRUE(res.Ok()) << FormatDiags(res);
    Kernel k(*res.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "SV2009=12,10,1\n");
  }

  // Negative: 2009 constructs rejected under IEEE 1800-2005 edition.
  {
    auto r1 = CompileSv(
        "package p1; endpackage package p2; export p1::*; endpackage\n"
        "module top; endmodule\n",
        "sv2009_rej_export.sv", LrmEdition::kSv2005);
    EXPECT_FALSE(r1.Ok());

    auto r2 = CompileSv("module top; let f(x) = x + 1; endmodule\n", "sv2009_rej_let.sv",
                        LrmEdition::kSv2005);
    EXPECT_FALSE(r2.Ok());

    auto r3 = CompileSv("module top(input logic rst); default disable iff (rst); endmodule\n",
                        "sv2009_rej_defdis.sv", LrmEdition::kSv2005);
    EXPECT_FALSE(r3.Ok());

    auto r4 = CompileSv("module top; logic c; initial c = $inferred_clock; endmodule\n",
                        "sv2009_rej_infclk.sv", LrmEdition::kSv2005);
    EXPECT_FALSE(r4.Ok());
  }
}

// =============================================================================
// 4. IEEE 1800-2012: `interface class` Conformance (E3019), `nettype`,
//    & `interconnect`
// =============================================================================

void CheckClassExample(std::string_view declarations, std::string_view reason = {}) {
  const std::string src = "module top;\n" + std::string(declarations) + "\nendmodule\n";
  const auto result = CompileSv(src, "class_contract.sv");
  SCOPED_TRACE(src);
  if (reason.empty()) {
    EXPECT_TRUE(result.Ok()) << FormatDiags(result);
  } else {
    EXPECT_FALSE(result.Ok());
    EXPECT_NE(FormatDiags(result).find(reason), std::string::npos) << FormatDiags(result);
  }
}

TEST(SvppIeeeEditionsTest, ClassParametersThroughHandlesAndConstantExpressions) {
  auto result = CompileSv(R"sv(
    module top;
      class Box #(parameter N=7);
        localparam int M = N+1;
      endclass
      Box #(34) obj;
      Box other;
      typedef Box #(17) Alias;
      localparam int via_alias = Alias::N;
      localparam int a = Box#()::N;
      localparam int b = Box#(.N(10))::M + 2;
      localparam int WIDTH = 5;
      wire [Box#(WIDTH)::N-1:0] bus;
      initial begin
        obj = new;
        $display("%0d %0d %0d %0d %0d %0d", obj.N, other.N, a, b, $bits(bus), via_alias);
      end
    endmodule
  )sv",
                          "class_values.sv");
  ASSERT_TRUE(result.Ok()) << FormatDiags(result);
  ASSERT_TRUE(result.design.has_value());
  Kernel kernel(*result.design);
  const auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "34 7 7 13 5 17\n");
  CheckClassExample("class Box #(int N=7); endclass localparam int v=Box::N;");
  CheckClassExample("class BoxReq #(int N); endclass localparam int v=BoxReq::N;",
                    "explicit specialization");
}

TEST(SvppIeeeEditionsTest, ImplicitNetDeclarationsAndScope) {
  auto result = CompileSv(R"sv(
    module leaf(input a, output b); assign b = a; endmodule
    module top;
      assign reduced = |4'b0110;
      leaf u0(reduced, out);
      leaf u1(.a(out), .b(named_out));
      for (genvar i=0; i<2; i++) begin : g
        assign local_net = i;
      end
      initial begin
        #1;
        $display("%b %b %b", reduced, out, named_out);
      end
    endmodule
  )sv",
                          "implicit_nets.sv");
  ASSERT_TRUE(result.Ok()) << FormatDiags(result);
  ASSERT_TRUE(result.design.has_value());
  Kernel kernel(*result.design);
  const auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "1 1 1\n");
  EXPECT_TRUE(result.design->FindSignal("top.g[0].local_net").has_value());
  EXPECT_TRUE(result.design->FindSignal("top.g[1].local_net").has_value());
  EXPECT_FALSE(result.design->FindSignal("top.local_net").has_value());
  for (auto src :
       {"module top; wire a; assign a=typo; endmodule", "module top; initial typo=1; endmodule",
        "module leaf(input a); endmodule module top; leaf u(.a); endmodule",
        "module leaf(input a); endmodule module top; leaf u(.*); endmodule",
        "module top; wire a; assign a=typo.x; endmodule"}) {
    auto bad = CompileSv(src, "implicit_bad.sv");
    EXPECT_FALSE(bad.Ok()) << src;
  }
}

TEST(SvppIeeeEditionsTest, DefaultNetTypeFollowsActiveDirectives) {
  auto bad = CompileSv(R"sv(
    `default_nettype none
    module strict; assign x = 1; endmodule
    `default_nettype wire
    module other; assign y = 1; endmodule
  )sv",
                       "mixed_bad.sv");
  ASSERT_FALSE(bad.Ok());
  EXPECT_TRUE(HasDiagCode(bad, DiagnosticCode::kElabDefaultNettypeNone)) << FormatDiags(bad);
  auto good = CompileSv(R"sv(
    `default_nettype none
    module strict; wire x; assign x = 1; endmodule
    `resetall
    `ifdef NEVER_DEFINED
      `default_nettype none
    `endif
    module other; assign y = 1; endmodule
    `default_nettype none
  )sv",
                        "mixed_good.sv");
  EXPECT_TRUE(good.Ok()) << FormatDiags(good);
}

TEST(SvppIeeeEditionsTest, ParameterizedClassScopeResolution) {
  const std::string cls = R"sv(
    class Box #(int N=7);
      static int data;
      static function int size(); return Box::N; endfunction
    endclass
  )sv";
  // When all non-localparam parameters have defaults, bare `Box::member` resolves to the
  // canonical default specialization.
  CheckClassExample(cls + "initial $display(Box::N);");
  CheckClassExample(cls + "initial Box /* #() */ ::data = 2;");
  CheckClassExample(cls + "initial $display(Box::size());");
  CheckClassExample(cls + R"sv(
    typedef Box Alias;
    initial begin
      Box /* default */ #()::data = 2;
      $display(Box#(2)::N, Alias::N, Box#()::size());
    end
  )sv");

  // When a non-localparam parameter lacks a default, bare `Req::member` still requires explicit
  // specialization.
  const std::string req_cls = R"sv(
    class Req #(int N);
      static int data;
      static function int size(); return Req::N; endfunction
    endclass
  )sv";
  CheckClassExample(req_cls + "initial $display(Req::N);", "explicit specialization");
  CheckClassExample(req_cls + "initial Req /* #() */ ::data = 2;", "explicit specialization");
  CheckClassExample(req_cls + "initial $display(Req::size());", "explicit specialization");
}

TEST(SvppIeeeEditionsTest, InterfaceClassTypeScopeAndOrder) {
  const std::string iface = R"sv(
    interface class I;
      typedef int data_t;
      pure virtual function void put(data_t value);
    endclass
  )sv";
  const std::string impl = R"sv(
    class C implements I;
      virtual function void put(I::data_t value); $display(value); endfunction
    endclass
  )sv";
  CheckClassExample(iface + impl);
  CheckClassExample(iface + R"sv(
    class C implements I;
      virtual function void put(data_t value); $display(value); endfunction
    endclass
  )sv",
                    "not inherited through implements");
  CheckClassExample(iface + R"sv(
    class C implements I;
      typedef int data_t;
      virtual function void put(data_t value); $display(value); endfunction
    endclass
  )sv");
  CheckClassExample(iface + R"sv(
    class Base; typedef int data_t; endclass
    class C extends Base implements I;
      virtual function void put(data_t value); $display(value); endfunction
    endclass
  )sv");
  CheckClassExample("typedef interface class I;" + impl + iface, "declared before use");
  CheckClassExample("typedef interface class I;" + iface + impl);
  CheckClassExample(iface + "virtual class C #(type T=I) implements T; endclass", "type parameter");
  CheckClassExample(iface + "interface class J #(type T=I) extends T; endclass", "type parameter");
  CheckClassExample("class B; endclass class C #(type T=B) extends T; endclass");
}

TEST(SvppIeeeEditionsTest, InterfacePrototypeCompatibility) {
  const std::string left = "interface class L; pure virtual function int f(int v); endclass ";
  const std::string impl =
      " class C implements L,R; virtual function int f(int v); return v; endfunction endclass";
  CheckClassExample(left + "interface class R; pure virtual function int f(int v); endclass" +
                    impl);
  CheckClassExample(left +
                    "interface class R; pure virtual function bit signed [31:0] f(bit signed "
                    "[31:0] v); endclass" +
                    impl);
  for (const auto* prototype : {"int f(bit signed [0:31] v)", "void f(int v)", "int f(string v)",
                                "int f(output int v)", "int f(int unsigned v)", "int f(int w)"}) {
    std::string declarations = left;
    declarations += "interface class R; pure virtual function ";
    declarations += prototype;
    declarations += "; endclass";
    declarations += impl;
    CheckClassExample(declarations, "conflicting interface class prototypes");
  }
}

TEST(SvppIeeeEditionsTest, InterfaceClassSpecializationIdentity) {
  const std::string parents = R"sv(
    interface class L #(type T=logic); endclass
    interface class R #(type T=logic); endclass
  )sv";
  CheckClassExample(parents + "interface class Both extends L,R; endclass",
                    "inherited interface class declaration");
  CheckClassExample(parents + "interface class Both extends L,R; typedef logic T; endclass");
  CheckClassExample(parents + "class Both implements L,R; endclass");
  const std::string ints = R"sv(
    interface class Root #(type T=int); endclass
    interface class L extends Root#(int); endclass
  )sv";
  CheckClassExample(ints +
                    "interface class R extends Root#(bit signed [31:0]); endclass interface class "
                    "Both extends L,R; endclass");
  CheckClassExample(ints +
                        "interface class R extends Root#(bit signed [0:31]); endclass interface "
                        "class Both extends L,R; endclass",
                    "inherited interface class declaration");
  const std::string diamond = R"sv(
    interface class Root #(type T=bit);
      pure virtual function T get();
    endclass
    interface class L extends Root#(bit); endclass
    interface class R #(type U=bit) extends Root#(U); endclass
  )sv";
  CheckClassExample(diamond + "interface class Both extends L,R#(); endclass");
  CheckClassExample(diamond + "interface class Both extends L,R#(.U(bit)); endclass");
  CheckClassExample(diamond + "interface class Both extends L,R#(string); endclass",
                    "conflicting interface class prototypes");
}

TEST(SvppIeeeEditionsTest, Sv2012InterfaceClassConformanceNettypeAndInterconnect) {
  // Positive: `interface class` hierarchy + concrete `implements` + `nettype` + `interconnect`.
  {
    constexpr const char* kOk2012 = R"sv(
package ic_ok_pkg;
  interface class IRoot;
    typedef int tag_t;
    pure virtual function void reset_it();
  endclass

  interface class IExt extends IRoot;
    pure virtual function tag_t get_tag();
  endclass

  class Concrete implements IExt;
    int val = 7;
    virtual function void reset_it();
      val = 0;
    endfunction
    virtual function int get_tag();
      return val;
    endfunction
  endclass

  nettype int int_nt;
endpackage

module top;
  import ic_ok_pkg::*;
  int_nt bus;
  interconnect ic_wire;
  assign bus = 55;
  initial begin
    automatic Concrete c = new();
    #1;
    $display("SV2012 tag=%0d bus=%0d", c.get_tag(), bus);
    $finish;
  end
endmodule
)sv";
    auto ok = CompileSv(kOk2012, "sv2012_ok.sv", LrmEdition::kSv2012);
    ASSERT_TRUE(ok.Ok()) << FormatDiags(ok);
    Kernel k(*ok.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "SV2012 tag=7 bus=55\n");
  }

  // Negative (a1): `interface class` with data property -> E3019.
  {
    constexpr const char* kBadProp = R"sv(
interface class IBadProp;
  int illegal_data;
  pure virtual function void f();
endclass
module top; endmodule
)sv";
    auto res = CompileSv(kBadProp, "sv2012_ic_bad_prop.sv", LrmEdition::kSv2012);
    ASSERT_FALSE(res.Ok());
    EXPECT_TRUE(HasDiagCode(res, DiagnosticCode::kElabInterfaceClassConformance))
        << FormatDiags(res);
  }

  // Negative (a2): `interface class` with non-pure method -> E3019.
  {
    constexpr const char* kBadMethod = R"sv(
interface class IBadMethod;
  virtual function void not_pure();
  endfunction
endclass
module top; endmodule
)sv";
    auto res = CompileSv(kBadMethod, "sv2012_ic_bad_method.sv", LrmEdition::kSv2012);
    ASSERT_FALSE(res.Ok());
    EXPECT_TRUE(HasDiagCode(res, DiagnosticCode::kElabInterfaceClassConformance))
        << FormatDiags(res);
  }

  // Negative (b): concrete class missing transitive pure virtual method -> E3019.
  {
    constexpr const char* kMissingImpl = R"sv(
interface class IA;
  pure virtual function void must_impl_a();
endclass
interface class IB extends IA;
  pure virtual function void must_impl_b();
endclass
class Incomplete implements IB;
  virtual function void must_impl_b();
  endfunction
endclass
module top; endmodule
)sv";
    auto res = CompileSv(kMissingImpl, "sv2012_ic_missing_impl.sv", LrmEdition::kSv2012);
    ASSERT_FALSE(res.Ok());
    EXPECT_TRUE(HasDiagCode(res, DiagnosticCode::kElabInterfaceClassConformance))
        << FormatDiags(res);
  }

  // Negative (c1): concrete class `extends` an `interface class` -> E3019.
  {
    constexpr const char* kBadExt = R"sv(
interface class IIface;
  pure virtual function void f();
endclass
class BadExt extends IIface;
  virtual function void f();
  endfunction
endclass
module top; endmodule
)sv";
    auto res = CompileSv(kBadExt, "sv2012_ic_bad_ext.sv", LrmEdition::kSv2012);
    ASSERT_FALSE(res.Ok());
    EXPECT_TRUE(HasDiagCode(res, DiagnosticCode::kElabInterfaceClassConformance))
        << FormatDiags(res);
  }

  // Negative (c2): `interface class` `implements` another `interface class` -> E3019.
  {
    constexpr const char* kBadImpl = R"sv(
interface class IBase;
  pure virtual function void f();
endclass
interface class IBad implements IBase;
  pure virtual function void g();
endclass
module top; endmodule
)sv";
    auto res = CompileSv(kBadImpl, "sv2012_ic_bad_impl.sv", LrmEdition::kSv2012);
    ASSERT_FALSE(res.Ok());
    EXPECT_TRUE(HasDiagCode(res, DiagnosticCode::kElabInterfaceClassConformance))
        << FormatDiags(res);
  }

  // Edition gating: 2012 constructs rejected under IEEE 1800-2009.
  {
    auto r1 = CompileSv(
        "interface class I; pure virtual function void f(); endclass\nmodule top; endmodule\n",
        "sv2012_rej_ic.sv", LrmEdition::kSv2009);
    EXPECT_FALSE(r1.Ok());

    auto r2 = CompileSv("module top; nettype real rn; endmodule\n", "sv2012_rej_nettype.sv",
                        LrmEdition::kSv2009);
    EXPECT_FALSE(r2.Ok());

    auto r3 = CompileSv("module top; interconnect w; endmodule\n", "sv2012_rej_interconnect.sv",
                        LrmEdition::kSv2009);
    EXPECT_FALSE(r3.Ok());
  }
}

// =============================================================================
// 5. IEEE 1800-2017: Deferred Assertions (`assert #0`, `assert final`) & Casts
// =============================================================================

TEST(SvppIeeeEditionsTest, Sv2017DeferredAssertionsAndCasts) {
  constexpr const char* kSrc = R"sv(
module top;
  logic [7:0] a = 8'hAB;
  logic [7:0] y;

  localparam int C1 = int'(8'hFF);
  localparam logic [3:0] C2 = 4'(8'hAB);
  localparam int C3 = signed'(4'b1111);

  assert final (a == a);
  assume #0 (a == a);
  cover final (a != 8'h00);

  always_comb begin
    y = logic [7:0]'(a);
    assert #0 (y == a);
    assert final (y == a);
  end

  initial begin
    #1;
    $display("SV2017 C1=%0d C2=%0h C3=%0d Y=%0h", C1, C2, C3, y);
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "sv2017_deferred_casts.sv", LrmEdition::kSv2017);
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  Kernel k(*res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "SV2017 C1=255 C2=b C3=-1 Y=ab\n");

  // `assert final` requires IEEE 1800-2012+ (rejected in IEEE 1800-2009).
  {
    auto rej = CompileSv("module m(input logic a); assert final (a); endmodule\n",
                         "sv2017_rej_assert_final.sv", LrmEdition::kSv2009);
    EXPECT_FALSE(rej.Ok());
  }
}

// =============================================================================
// 6. IEEE 1800-2023: Triple-Quoted Strings, Override Specifiers, `new(default)`,
//    `weak_reference`, `array::map`, `type()` Ops, Restricted Type Params,
//    `union soft packed`, Elab `$error`, & `` `ifdef `` Boolean Expressions
// =============================================================================

TEST(SvppIeeeEditionsTest, Sv2023TripleQuoteOverridesWeakRefArrayMapAndTypeOps) {
  // (a) Triple-quoted multiline strings (full compile + simulation) + 2017 rejection.
  {
    constexpr const char* kTqSrc = R"sv(
module top;
  string s;
  initial begin
    s = """alpha
beta""";
    $display("TQ=%0d", s.len());
    $finish;
  end
endmodule
)sv";
    auto ok = CompileSv(kTqSrc, "sv2023_tq_ok.sv", LrmEdition::kSv2023);
    ASSERT_TRUE(ok.Ok()) << FormatDiags(ok);
    Kernel k(*ok.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "TQ=10\n");

    auto rej = CompileSv(kTqSrc, "sv2023_tq_rej17.sv", LrmEdition::kSv2017);
    EXPECT_FALSE(rej.Ok());
  }

  // (b) Override specifiers (`:initial`, `:extends`, `:final`) + `new(default)` forwarding
  //     (compile/elab + simulation) + 2017 rejection.
  {
    constexpr const char* kOverrideCtorSrc = R"sv(
class Base;
  int v;
  function new(int init_v = 9);
    v = init_v;
  endfunction
  virtual function :initial int step();
    return v;
  endfunction
endclass

class Mid extends Base;
  function new(default);
  endfunction
  virtual function :extends :final int step();
    return v + 1;
  endfunction
endclass

module top;
  initial begin
    automatic Mid m = new(41);
    $display("OV=%0d", m.step());
    $finish;
  end
endmodule
)sv";
    auto ok = CompileSv(kOverrideCtorSrc, "sv2023_override_ctor.sv", LrmEdition::kSv2023);
    ASSERT_TRUE(ok.Ok()) << FormatDiags(ok);
    Kernel k(*ok.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "OV=42\n");

    auto rej_ov = CompileSv(R"sv(
class B;
  virtual function :initial void f(); endfunction
endclass
module top; endmodule
)sv",
                            "sv2023_override_rej17.sv", LrmEdition::kSv2017);
    EXPECT_FALSE(rej_ov.Ok());

    auto rej_ctor = CompileSv(R"sv(
class B;
  function new(int a = 0); endfunction
endclass
class D extends B;
  function new(default); endfunction
endclass
module top; endmodule
)sv",
                              "sv2023_new_default_rej17.sv", LrmEdition::kSv2017);
    EXPECT_FALSE(rej_ctor.Ok());
  }

  // (c) `weak_reference#(T)` & `array::map`: frontend parse, elaboration, and semantic call
  //     binding (`sv::sema::TypeResolver`) verified in IEEE 1800-2023; 2017 edition rejected.
  //     (Runtime IR lowering for `weak_reference` and `array::map` is not yet implemented in
  //     `svpp_sim`, so this block explicitly verifies frontend parse + sema + edition gating.)
  {
    constexpr const char* kWrMapSrc = R"sv(
package wr_pkg;
  class MyItem;
    int id;
  endclass
endpackage

module top;
  import wr_pkg::*;
  initial begin
    automatic MyItem it;
    automatic weak_reference #(MyItem) wr1;
    automatic std::weak_reference #(MyItem) wr2;
    automatic longint wid;
    automatic int arr[4];
    automatic int mapped[$];

    it = wr1.get();
    wr1.clear();
    wid = wr2.get_id();
    mapped = arr.map(x) with (x * 2);
  end
endmodule
)sv";
    SourceManager sm;
    PreprocessOptions pp_opts;
    pp_opts.edition_policy = EditionPolicy::All(LrmEdition::kSv2023);
    FeatureFlags flags;
    flags.edition = LrmEdition::kSv2023;
    flags.edition_policy = pp_opts.edition_policy;
    auto cu = ParseSourceString(sm, "sv2023_wr_map.sv", kWrMapSrc, pp_opts, flags);
    ASSERT_TRUE(cu.has_value()) << cu.error().Format();
    auto elab = Elaborate(*cu, ElaborateOptions{.sources = &sm});
    ASSERT_TRUE(elab.has_value()) << elab.error().Format();

    const DesignIndex idx = DesignIndex::Build(*cu);
    const TypeResolver resolver(idx);
    const auto* top_mod = idx.FindModule("top");
    ASSERT_NE(top_mod, nullptr);
    ScopeContext ctx = resolver.MakeModuleScope(top_mod->id);

    bool bound_get = false;
    bool bound_clear = false;
    bool bound_get_id = false;
    bool bound_map = false;
    for (const auto& item : cu->modules[0].items) {
      if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&item.node);
          proc != nullptr && proc->body != nullptr) {
        if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node);
            blk != nullptr) {
          for (const auto& lv : blk->local_vars) {
            ctx.local_vars.insert_or_assign(lv.name, &lv);
          }
          auto check_call = [&](const sv::syntax::CallExpr& call) {
            const CallBinding cb = resolver.BindCall(call, ctx);
            if (cb.formatted_callee == "weak_reference::get") {
              bound_get = cb.is_bound && (cb.return_type_name == "MyItem");
            } else if (cb.formatted_callee == "weak_reference::clear") {
              bound_clear = cb.is_bound && (cb.return_type_name == "void");
            } else if (cb.formatted_callee == "weak_reference::get_id") {
              bound_get_id = cb.is_bound && (cb.return_type_name == "longint");
            } else if (cb.formatted_callee.ends_with(".map")) {
              bound_map = cb.is_bound && (cb.return_type.width == 32u);
            }
          };
          for (const auto& st : blk->stmts) {
            if (const auto* as = std::get_if<sv::syntax::AssignStmt>(&st->node);
                as != nullptr && as->rhs != nullptr) {
              if (const auto* call = std::get_if<sv::syntax::CallExpr>(&as->rhs->node);
                  call != nullptr) {
                check_call(*call);
              }
            } else if (const auto* es = std::get_if<sv::syntax::ExprStmt>(&st->node);
                       es != nullptr && es->expr != nullptr) {
              if (const auto* call = std::get_if<sv::syntax::CallExpr>(&es->expr->node);
                  call != nullptr) {
                check_call(*call);
              }
            }
          }
        }
      }
    }
    EXPECT_TRUE(bound_get);
    EXPECT_TRUE(bound_clear);
    EXPECT_TRUE(bound_get_id);
    EXPECT_TRUE(bound_map);

    auto rej_wr =
        CompileSv("class C; endclass\nmodule top; std::weak_reference #(C) w; endmodule\n",
                  "sv2023_wr_rej17.sv", LrmEdition::kSv2017);
    EXPECT_FALSE(rej_wr.Ok());

    auto rej_map =
        CompileSv("module top; int a[2], b[$]; initial b = a.map(x) with (x + 1); endmodule\n",
                  "sv2023_map_rej17.sv", LrmEdition::kSv2017);
    EXPECT_FALSE(rej_map.Ok());
  }

  // (d) `type(a) == type(b)`, `type(a + b)`, & restricted type parameters (pos + neg + 2017 rej).
  {
    constexpr const char* kTypeOpsOk = R"sv(
package rtp_pkg;
  typedef enum logic [1:0] { S_IDLE = 0, S_RUN = 1 } state_e;
  typedef struct packed { logic [7:0] a; logic [7:0] b; } pair_s;
  interface class IRunner;
    pure virtual function void run();
  endclass
  class MyRunner implements IRunner;
    virtual function void run();
    endfunction
  endclass
endpackage

module worker #(
  parameter type enum E_T = rtp_pkg::state_e,
  parameter type struct S_T = rtp_pkg::pair_s,
  parameter type class C_T = rtp_pkg::MyRunner,
  parameter type interface class IC_T = rtp_pkg::IRunner
) ();
  E_T st;
  S_T pr;
endmodule

module top;
  import rtp_pkg::*;
  typedef logic [7:0] byte_t;
  localparam bit SAME_ALIAS = (type(byte_t) == type(logic [7:0]));
  localparam bit DIFF_WIDTH = (type(byte_t) == type(logic [15:0]));
  localparam bit DIFF_STATE = (type(byte_t) != type(bit [7:0]));
  localparam bit SAME_INT   = (type(int) == type(bit signed [31:0]));

  logic [7:0] a;
  logic [15:0] b;
  type(a + b) sum_w;

  worker #(.E_T(state_e), .S_T(pair_s), .C_T(MyRunner), .IC_T(IRunner)) u_ok();

  initial begin
    $display("TYPEOPS=%0b,%0b,%0b,%0b W=%0d",
             SAME_ALIAS, DIFF_WIDTH, DIFF_STATE, SAME_INT, $bits(sum_w));
    $finish;
  end
endmodule
)sv";
    auto ok = CompileSv(kTypeOpsOk, "sv2023_typeops_ok.sv", LrmEdition::kSv2023);
    ASSERT_TRUE(ok.Ok()) << FormatDiags(ok);
    Kernel k(*ok.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "TYPEOPS=1,0,1,1 W=16\n");

    // Negative: `parameter type enum` overridden with `int` -> E3021.
    constexpr const char* kBadRtp = R"sv(
module sub #(parameter type enum E_T = enum { A, B }) ();
endmodule
module top;
  sub #(.E_T(int)) u_bad();
endmodule
)sv";
    auto bad = CompileSv(kBadRtp, "sv2023_rtp_bad.sv", LrmEdition::kSv2023);
    ASSERT_FALSE(bad.Ok());
    EXPECT_TRUE(HasDiagCode(bad, DiagnosticCode::kElabRestrictedTypeParam)) << FormatDiags(bad);

    auto rej17 = CompileSv("module m #(parameter type enum T = int) (); endmodule\n",
                           "sv2023_rtp_rej17.sv", LrmEdition::kSv2017);
    EXPECT_FALSE(rej17.Ok());
  }

  // (e) `union soft packed` (positive compile + sim, 2017 rejection).
  {
    constexpr const char* kSoftUnion = R"sv(
module top;
  typedef union soft packed {
    logic [7:0] a;
    logic [3:0] b;
  } u_soft_t;
  u_soft_t u;
  initial begin
    u.a = 8'h5A;
    $display("SOFTU=%0h", u.a);
    $finish;
  end
endmodule
)sv";
    auto ok = CompileSv(kSoftUnion, "sv2023_soft_union_ok.sv", LrmEdition::kSv2023);
    ASSERT_TRUE(ok.Ok()) << FormatDiags(ok);
    Kernel k(*ok.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "SOFTU=5a\n");

    auto rej17 = CompileSv(kSoftUnion, "sv2023_soft_union_rej17.sv", LrmEdition::kSv2017);
    EXPECT_FALSE(rej17.Ok());
  }

  // (f) Elaboration severity tasks (`$error` in active vs inactive generate branch).
  {
    constexpr const char* kElabSevOk = R"sv(
module top #(parameter int W = 8) ();
  generate
    if (W == 0) begin : g_dead
      $error("dead branch must not fire");
    end else begin : g_live
      $warning("elab width %0d", W);
      $info("elab note %0d", W);
    end
  endgenerate
  initial begin
    $display("ELAB_SEV_OK=%0d", W);
    $finish;
  end
endmodule
)sv";
    auto ok = CompileSv(kElabSevOk, "sv2023_elab_sev_ok.sv", LrmEdition::kSv2023);
    ASSERT_TRUE(ok.Ok()) << FormatDiags(ok);
    EXPECT_TRUE(HasDiagCodeWithSeverity(ok, DiagnosticCode::kElabSeverityTask,
                                        DiagnosticSeverity::kWarning))
        << FormatDiags(ok);
    Kernel k(*ok.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "ELAB_SEV_OK=8\n");

    constexpr const char* kElabSevErr = R"sv(
module top #(parameter int W = 16) ();
  generate
    if (W > 8) begin : g_bad
      $error("unsupported width %0d", W);
    end
  endgenerate
endmodule
)sv";
    auto err = CompileSv(kElabSevErr, "sv2023_elab_sev_err.sv", LrmEdition::kSv2023);
    ASSERT_FALSE(err.Ok());
    EXPECT_TRUE(
        HasDiagCodeWithSeverity(err, DiagnosticCode::kElabSeverityTask, DiagnosticSeverity::kError))
        << FormatDiags(err);
    EXPECT_NE(FormatDiags(err).find("unsupported width 16"), std::string::npos) << FormatDiags(err);
  }

  // (g) IEEE 1800-2023 §22.6 `` `ifdef `` boolean operators (`!`, `&&`, `||`, `->`, `<->`, `()`).
  {
    constexpr const char* kIfdefBoolSrc = R"sv(
`define FEAT_A
`define FEAT_B
module top;
  localparam int MASK =
`ifdef (FEAT_A && FEAT_B)
    1
`else
    0
`endif
  +
`ifdef (!FEAT_C && (FEAT_A || FEAT_D))
    2
`else
    0
`endif
  +
`ifdef (FEAT_C -> FEAT_D)
    4
`else
    0
`endif
  +
`ifdef (FEAT_A <-> FEAT_B)
    8
`else
    0
`endif
  +
`ifdef (FEAT_A <-> FEAT_C)
    16
`else
    0
`endif
  ;
  initial begin
    $display("IFDEF_BOOL=%0d", MASK);
    $finish;
  end
endmodule
)sv";
    auto ok = CompileSv(kIfdefBoolSrc, "sv2023_ifdef_bool.sv", LrmEdition::kSv2023);
    ASSERT_TRUE(ok.Ok()) << FormatDiags(ok);
    Kernel k(*ok.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "IFDEF_BOOL=15\n");
  }
}

// =============================================================================
// 7. CRV Dollar Bounds, std::randomize Assoc Arrays, Foreach Member Guard,
//    Concat Force/Release, & Multi-Driver Stride Disjointness
// =============================================================================

class DeterministicArrayTestSolver final : public svpp::sim::ConstraintSolver {
 public:
  std::vector<svpp::sim::SolveRequest> requests;

  [[nodiscard]] std::string_view BackendName() const noexcept override { return "test:det"; }
  [[nodiscard]] svpp::Status RegisterClass(const svpp::ir::ConstraintClassIR&) noexcept override {
    return svpp::OkStatus();
  }
  [[nodiscard]] svpp::Result<svpp::sim::SolveOutcome> Solve(
      const svpp::sim::SolveRequest& req) noexcept override {
    requests.push_back(req);
    svpp::sim::SolveOutcome out;
    out.sat = true;
    for (const auto& f : req.adhoc_fields) {
      if (!f.is_array) {
        continue;
      }
      const auto it = req.array_values.find(f.name);
      std::vector<svpp::Logic4> next;
      if (it != req.array_values.end()) {
        next.reserve(it->second.size());
        for (size_t idx = 0u; idx < it->second.size(); ++idx) {
          const uint64_t cur = it->second[idx].ToU64().value_or(0u);
          next.push_back(svpp::Logic4::FromU64(f.elem_width, cur + 100u + idx, f.elem_signed));
        }
      }
      out.array_assignments.insert_or_assign(f.name, std::move(next));
    }
    return out;
  }
  void SetSeed(uint32_t) noexcept override {}
  void ResetObjectState(svpp::ObjectId) noexcept override {}
  [[nodiscard]] std::shared_ptr<const svpp::sim::SolverSnapshotData> CaptureSnapshot()
      const noexcept override {
    return nullptr;
  }
  void RestoreSnapshot(
      const std::shared_ptr<const svpp::sim::SolverSnapshotData>&) noexcept override {}
  [[nodiscard]] const std::vector<svpp::sim::SolveOutcome>& RecentUnsatDiagnostics()
      const noexcept override {
    return unsat_;
  }

 private:
  std::vector<svpp::sim::SolveOutcome> unsat_;
};

TEST(SvppIeeeEditionsTest, CrvDollarBoundsInDistAndInside) {
  constexpr const char* kSrc = R"sv(
class BoundsPkt;
  rand bit [7:0] u8;
  rand byte      s8;
  constraint c_dist_u { u8 dist { [$:10] := 1, [64:$] := 1 }; }
  constraint c_dist_s { s8 dist { [$:-10] := 1, [20:$] := 1 }; }
  constraint c_in_u   { u8 inside { [$:2], [10:$] }; }
  constraint c_in_s   { s8 inside { [$:-5], [10:$] }; }
endclass
module top;
  BoundsPkt p;
endmodule
)sv";
  auto res = CompileSv(kSrc, "crv_dollar_bounds.sv", LrmEdition::kSv2023, EditionPolicy::All(),
                       /*enable_crv=*/true);
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  ASSERT_TRUE(res.design.has_value());
  ASSERT_EQ(res.design->constraint_classes.size(), 1u);

  const auto& cc = res.design->constraint_classes[0];
  auto as_i64 = [](const svpp::ir::ConstraintExprPtr& e) -> std::optional<int64_t> {
    if (!e) {
      return std::nullopt;
    }
    const auto* ce = std::get_if<svpp::ir::CConstExpr>(&e->node);
    if (!ce || !ce->value.IsKnown()) {
      return std::nullopt;
    }
    return static_cast<int64_t>(ce->value.Resize(64u, ce->value.IsSigned()).ToU64().value_or(0u));
  };

  bool checked_dist_u = false;
  bool checked_dist_s = false;
  bool checked_in_u = false;
  bool checked_in_s = false;
  for (const auto& blk : cc.constraints) {
    ASSERT_EQ(blk.items.size(), 1u);
    if (blk.name == "c_dist_u") {
      const auto* dc = std::get_if<svpp::ir::DistConstraintItem>(&blk.items[0].node);
      ASSERT_NE(dc, nullptr);
      ASSERT_EQ(dc->items.size(), 2u);
      EXPECT_EQ(as_i64(dc->items[0].low), 0);
      EXPECT_EQ(as_i64(dc->items[1].high), 255);
      checked_dist_u = true;
    } else if (blk.name == "c_dist_s") {
      const auto* dc = std::get_if<svpp::ir::DistConstraintItem>(&blk.items[0].node);
      ASSERT_NE(dc, nullptr);
      ASSERT_EQ(dc->items.size(), 2u);
      EXPECT_EQ(as_i64(dc->items[0].low), -128);
      EXPECT_EQ(as_i64(dc->items[1].high), 127);
      checked_dist_s = true;
    } else if (blk.name == "c_in_u") {
      const auto* ei = std::get_if<svpp::ir::ConstraintExprItem>(&blk.items[0].node);
      ASSERT_NE(ei, nullptr);
      const auto* ins = std::get_if<svpp::ir::CInsideExpr>(&ei->expr->node);
      ASSERT_NE(ins, nullptr);
      ASSERT_EQ(ins->ranges.size(), 2u);
      EXPECT_EQ(as_i64(ins->ranges[0].low), 0);
      EXPECT_EQ(as_i64(ins->ranges[1].high), 255);
      checked_in_u = true;
    } else if (blk.name == "c_in_s") {
      const auto* ei = std::get_if<svpp::ir::ConstraintExprItem>(&blk.items[0].node);
      ASSERT_NE(ei, nullptr);
      const auto* ins = std::get_if<svpp::ir::CInsideExpr>(&ei->expr->node);
      ASSERT_NE(ins, nullptr);
      ASSERT_EQ(ins->ranges.size(), 2u);
      EXPECT_EQ(as_i64(ins->ranges[0].low), -128);
      EXPECT_EQ(as_i64(ins->ranges[1].high), 127);
      checked_in_s = true;
    }
  }
  EXPECT_TRUE(checked_dist_u);
  EXPECT_TRUE(checked_dist_s);
  EXPECT_TRUE(checked_in_u);
  EXPECT_TRUE(checked_in_s);
}

TEST(SvppIeeeEditionsTest, StdRandomizeAssocArrayIntStringAndEmpty) {
  constexpr const char* kSrc = R"sv(
module top;
  int aa_int[int];
  int aa_str[string];
  int aa_empty[int];
  int ok1, ok2, ok3;
  initial begin
    aa_int[10] = 3;
    aa_int[2] = 1;
    aa_int[5] = 2;
    aa_str["beta"] = 20;
    aa_str["alpha"] = 10;
    ok1 = std::randomize(aa_int);
    ok2 = std::randomize(aa_str);
    ok3 = std::randomize(aa_empty);
    $display("OK=%0d,%0d,%0d INT=%0d:%0d,%0d,%0d STR=%0d:%0d,%0d EMP=%0d",
             ok1, ok2, ok3,
             aa_int.num(), aa_int[2], aa_int[5], aa_int[10],
             aa_str.num(), aa_str["alpha"], aa_str["beta"],
             aa_empty.num());
    $finish;
  end
endmodule
)sv";
  auto res = CompileSv(kSrc, "std_randomize_assoc.sv", LrmEdition::kSv2023, EditionPolicy::All(),
                       /*enable_crv=*/true);
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  ASSERT_TRUE(res.design.has_value());

  DeterministicArrayTestSolver solver;
  Kernel k(*res.design);
  k.SetConstraintSolver(&solver);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "OK=1,1,1 INT=3:101,103,105 STR=2:110,121 EMP=0\n");

  ASSERT_EQ(solver.requests.size(), 3u);
  for (const auto& req : solver.requests) {
    ASSERT_EQ(req.adhoc_fields.size(), 1u);
    EXPECT_TRUE(req.adhoc_fields[0].is_array);
    EXPECT_FALSE(req.adhoc_fields[0].is_dynamic_array);
    EXPECT_EQ(req.adhoc_fields[0].fixed_array_size, 0u);
  }
}

TEST(SvppIeeeEditionsTest, CrvForeachMemberExprWithIterVarRejected) {
  constexpr const char* kInlineSrc = R"sv(
class Outer;
  int x;
endclass
class Holder;
  rand int arr[4];
endclass
module top;
  Outer outer_objs[4];
  int i = 0;
  initial begin
    automatic Holder h = new();
    void'(h.randomize() with {
      foreach (arr[i]) {
        arr[i] == outer_objs[i].x;
      }
    });
  end
endmodule
)sv";
  auto inline_res = CompileSv(kInlineSrc, "crv_foreach_member_inline_rej.sv", LrmEdition::kSv2023,
                              EditionPolicy::All(), /*enable_crv=*/true);
  EXPECT_FALSE(inline_res.Ok()) << "expected foreach MemberExpr using iter var to fail";
  EXPECT_NE(FormatDiags(inline_res).find("unsupported expression inside constraint"),
            std::string::npos)
      << FormatDiags(inline_res);

  constexpr const char* kSizeSrc = R"sv(
module top;
  int q2d[4][$];
  int arr[4];
  int i = 0;
  initial begin
    void'(std::randomize(arr) with {
      foreach (arr[i]) {
        arr[i] < q2d[i].size();
      }
    });
  end
endmodule
)sv";
  auto size_res = CompileSv(kSizeSrc, "crv_foreach_size_iter_rej.sv", LrmEdition::kSv2023,
                            EditionPolicy::All(), /*enable_crv=*/true);
  EXPECT_FALSE(size_res.Ok()) << "expected foreach .size() using iter var to fail";
}

TEST(SvppIeeeEditionsTest, ConcatForceReleaseAndDynamicRhsTracking) {
  constexpr const char* kSrc = R"sv(
module top;
  logic [3:0] a;
  logic [7:0] b;
  logic [3:0] c;
  logic [11:0] dyn_bus;
  logic [3:0] pa, pb;

  assign a = 4'h1;
  assign b = 8'h52;
  assign c = 4'h3;

  initial begin
    dyn_bus = 12'hDEF;
    pa = 4'h0;
    pb = 4'h0;
    #1;
    force {a, b[3:0], c} = 12'hABC;
    #1;
    $display("F1=%h_%h_%h", a, b, c);
    release {a, b[3:0], c};
    #1;
    $display("R1=%h_%h_%h", a, b, c);
    force {{a, b[3:0]}, c} = dyn_bus;
    #1;
    $display("F2=%h_%h_%h", a, b, c);
    dyn_bus = 12'h789;
    #1;
    $display("F3=%h_%h_%h", a, b, c);
    release {{a, b[3:0]}, c};
    #1;
    $display("R2=%h_%h_%h", a, b, c);
    assign {pa, pb} = 8'h6E;
    #1;
    $display("PA=%h_%h", pa, pb);
    deassign {pa, pb};
    pa = 4'h4;
    pb = 4'h5;
    #1;
    $display("DA=%h_%h", pa, pb);
    $finish;
  end
endmodule
)sv";
  auto res = CompileSv(kSrc, "concat_force_release.sv");
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  ASSERT_TRUE(res.design.has_value());
  Kernel k(*res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text,
            "F1=a_5b_c\n"
            "R1=1_52_3\n"
            "F2=d_5e_f\n"
            "F3=7_58_9\n"
            "R2=1_52_3\n"
            "PA=6_e\n"
            "DA=4_5\n");
}

TEST(SvppIeeeEditionsTest, AlwaysFfMultiDriverStrideAndMultiDimDisjointness) {
  // Positive: disjoint struct fields on packed & unpacked arrays, mixed static/dynamic, and 2D.
  {
    constexpr const char* kOkSrc = R"sv(
module top;
  typedef struct packed {
    logic [7:0] f1;
    logic [7:0] f2;
  } pair_t;

  logic clk = 1'b0;
  logic [1:0] idx = 2'd1;
  pair_t [3:0] parr;
  pair_t [3:0] mix_parr;
  pair_t uarr [0:3];
  pair_t uarr_static [0:3];
  logic [7:0] mat [0:1][0:1];

  always_ff @(posedge clk) begin
    parr[idx].f1 <= 8'hA1;
    mix_parr[0].f1 <= 8'hB1;
    uarr[idx].f1 <= 8'hC1;
    uarr_static[0].f1 <= 8'hD1;
    mat[0][0] <= 8'hE1;
  end

  always_ff @(posedge clk) begin
    parr[idx].f2 <= 8'hA2;
    mix_parr[idx].f2 <= 8'hB2;
    uarr[idx].f2 <= 8'hC2;
    uarr_static[0].f2 <= 8'hD2;
    mat[0][1] <= 8'hE2;
  end

  initial begin
    #1 clk = 1'b1;
    #1;
    $display("MD_OK=%h_%h_%h_%h_%h_%h_%h_%h_%h_%h",
             parr[1].f1, parr[1].f2, mix_parr[0].f1, mix_parr[1].f2,
             uarr[1].f1, uarr[1].f2, uarr_static[0].f1, uarr_static[0].f2,
             mat[0][0], mat[0][1]);
    $finish;
  end
endmodule
)sv";
    auto ok = CompileSv(kOkSrc, "multidriver_disjoint_ok.sv");
    ASSERT_TRUE(ok.Ok()) << FormatDiags(ok);
    Kernel k(*ok.design);
    auto run = k.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, "MD_OK=a1_a2_b1_b2_c1_c2_d1_d2_e1_e2\n");
  }

  // Negative 1: same field on packed array of structs with dynamic indices still overlaps.
  {
    constexpr const char* kBadPacked = R"sv(
module top;
  typedef struct packed { logic [7:0] f1; logic [7:0] f2; } pair_t;
  logic clk = 1'b0;
  logic [1:0] i = 2'd0, j = 2'd1;
  pair_t [3:0] parr;
  always_ff @(posedge clk) parr[i].f1 <= 8'h11;
  always_ff @(posedge clk) parr[j].f1 <= 8'h22;
endmodule
)sv";
    auto bad = CompileSv(kBadPacked, "multidriver_packed_overlap_bad.sv");
    EXPECT_FALSE(bad.Ok()) << "expected packed array same-field overlap to fail";
    EXPECT_NE(FormatDiags(bad).find("cannot be driven by another process"), std::string::npos)
        << FormatDiags(bad);
  }

  // Negative 2: same field on unpacked array of structs with dynamic indices still overlaps.
  {
    constexpr const char* kBadUnpacked = R"sv(
module top;
  typedef struct packed { logic [7:0] f1; logic [7:0] f2; } pair_t;
  logic clk = 1'b0;
  logic [1:0] i = 2'd0, j = 2'd1;
  pair_t uarr [0:3];
  always_ff @(posedge clk) uarr[i].f1 <= 8'h11;
  always_ff @(posedge clk) uarr[j].f1 <= 8'h22;
endmodule
)sv";
    auto bad = CompileSv(kBadUnpacked, "multidriver_unpacked_overlap_bad.sv");
    EXPECT_FALSE(bad.Ok()) << "expected unpacked array same-field overlap to fail";
    EXPECT_NE(FormatDiags(bad).find("cannot be driven by another process"), std::string::npos)
        << FormatDiags(bad);
  }

  // Negative 3: unaligned dynamic indexed part-select (`sig[i +: 8][0]` vs `sig[j +: 8][1]`).
  {
    constexpr const char* kBadUnaligned = R"sv(
module top;
  logic clk = 1'b0;
  logic [4:0] i = 5'd1, j = 5'd0;
  logic [31:0] sig;
  always_ff @(posedge clk) sig[i +: 8][0] <= 1'b1;
  always_ff @(posedge clk) sig[j +: 8][1] <= 1'b0;
endmodule
)sv";
    auto bad = CompileSv(kBadUnaligned, "multidriver_unaligned_partselect_bad.sv");
    EXPECT_FALSE(bad.Ok()) << "expected unaligned dynamic part-select overlap to fail";
    EXPECT_NE(FormatDiags(bad).find("cannot be driven by another process"), std::string::npos)
        << FormatDiags(bad);
  }

  // Negative 4: non-power-of-2 narrow wrapped multiply (`(6 * 3) mod 16 == 2`) must NOT be
  // treated as stride-3 disjoint.
  {
    constexpr const char* kBadWrappedStride = R"sv(
module top;
  logic clk = 1'b0;
  logic [3:0] i = 4'd6, j = 4'd0;
  logic [23:0] sig;
  always_ff @(posedge clk) sig[(i * 4'd3) +: 3][0] <= 1'b1;
  always_ff @(posedge clk) sig[(j * 4'd3) +: 3][2] <= 1'b0;
endmodule
)sv";
    auto bad = CompileSv(kBadWrappedStride, "multidriver_wrapped_stride_bad.sv");
    EXPECT_FALSE(bad.Ok()) << "expected wrapped non-power-of-2 stride overlap to fail";
    EXPECT_NE(FormatDiags(bad).find("cannot be driven by another process"), std::string::npos)
        << FormatDiags(bad);
  }
}

TEST(SvppIeeeEditionsTest, StateBufferOverflowAndKernelInitGuard) {
  // 1. StateBuffer returns Invalid on planar limit overflow without shifting subsequent IDs.
  svpp::StateBuffer sb;
  const svpp::ArrayId a0 = sb.AddArray(32u, 4u, false, true, svpp::Logic4::Zero(32u));
  ASSERT_TRUE(a0.IsValid());
  EXPECT_EQ(a0.Index(), 0u);
  const svpp::ArrayId bad = sb.AddArray(1024u, 0x40000000u, false, true, svpp::Logic4::Zero(32u));
  EXPECT_FALSE(bad.IsValid());
  EXPECT_EQ(sb.ArrayCount(), 1u);
  const auto cert = sb.BuildLayoutCertificate();
  ASSERT_TRUE(cert.has_value()) << cert.error().message;
  EXPECT_TRUE(cert->Covers(sb));
  EXPECT_EQ(cert->total_array_words, 4u);

  // 2. Kernel must fail cleanly with ErrorCode::kResourceLimit (never silently shifting IDs).
  svpp::ir::SimDesign design;
  svpp::ir::SimScope top_sc;
  top_sc.id = svpp::ScopeId(0u);
  top_sc.name = "top";
  top_sc.full_path = "top";
  top_sc.module_name = "top";
  design.scopes.push_back(top_sc);
  design.arrays.push_back(svpp::ir::SimArray{
      .id = svpp::ArrayId(0u),
      .scope = svpp::ScopeId(0u),
      .name = "huge",
      .full_path = "top.huge",
      .elem_width = 1024u,
      .elem_signed = false,
      .elem_four_state = true,
      .dims = {svpp::ir::ArrayDimInfo{.left = 0, .right = 0x3FFFFFFF, .count = 0x40000000u}},
      .total_elems = 0x40000000u,
      .elem_init = svpp::Logic4::Zero(32u),
  });
  design.arrays.push_back(svpp::ir::SimArray{
      .id = svpp::ArrayId(1u),
      .scope = svpp::ScopeId(0u),
      .name = "small_after",
      .full_path = "top.small_after",
      .elem_width = 8u,
      .elem_signed = false,
      .elem_four_state = true,
      .dims = {svpp::ir::ArrayDimInfo{.left = 0, .right = 3, .count = 4u}},
      .total_elems = 4u,
      .elem_init = svpp::Logic4::Zero(8u),
  });
  Kernel k(design);
  EXPECT_FALSE(k.LayoutCertificate().valid);
  const auto res = k.Run();
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().code, svpp::ErrorCode::kResourceLimit);
  // Repeated Run() also reports the init error cleanly.
  const auto res2 = k.Run();
  ASSERT_FALSE(res2.has_value());
  EXPECT_EQ(res2.error().code, svpp::ErrorCode::kResourceLimit);
}

TEST(SvppIeeeEditionsTest, UnpackedArrayPortConnections1D2DInOut) {
  constexpr std::string_view kSv = R"sv(
module arr_worker(
  input  logic [7:0] in_1d   [0:3],
  output logic [7:0] out_1d  [0:3],
  input  logic [7:0] mat_in  [0:1][0:3],
  output logic [7:0] mat_out [0:1][0:3],
  inout  wire  [7:0] bidi    [0:1]
);
  always_comb begin
    for (int i = 0; i < 4; i++) begin
      out_1d[i] = in_1d[i] + 8'h10;
    end
    for (int r = 0; r < 2; r++) begin
      for (int c = 0; c < 4; c++) begin
        mat_out[r][c] = mat_in[r][c] ^ 8'h55;
      end
    end
  end
  assign bidi[1] = bidi[0] + 8'h05;
endmodule

module top;
  logic [7:0] src_1d  [0:3];
  logic [7:0] dst_1d  [0:3];
  logic [7:0] src_2d  [0:1][0:3];
  logic [7:0] dst_2d  [0:1][0:3];
  logic [7:0] drv0;
  wire  [7:0] shared  [0:1];
  assign shared[0] = drv0;

  arr_worker u_dut(
    .in_1d(src_1d),
    .out_1d(dst_1d),
    .mat_in(src_2d),
    .mat_out(dst_2d),
    .bidi(shared)
  );

  initial begin
    src_1d[0] = 8'h01; src_1d[1] = 8'h02; src_1d[2] = 8'h03; src_1d[3] = 8'h04;
    src_2d[0][0] = 8'hA0; src_2d[0][1] = 8'hA1; src_2d[0][2] = 8'hA2; src_2d[0][3] = 8'hA3;
    src_2d[1][0] = 8'hB0; src_2d[1][1] = 8'hB1; src_2d[1][2] = 8'hB2; src_2d[1][3] = 8'hB3;
    drv0 = 8'h20;
    #1;
    $display("T1:%02h,%02h,%02h,%02h|%02h,%02h",
             dst_1d[0], dst_1d[1], dst_1d[2], dst_1d[3], dst_2d[0][2], dst_2d[1][3]);
    src_1d[2] = 8'h40;
    src_2d[1][3] = 8'hF0;
    #3;
    $display("T4:%02h|%02h|%02h", dst_1d[2], dst_2d[1][3], shared[1]);
    $finish;
  end
endmodule
)sv";

  auto comp = CompileSv(kSv, "unpacked_array_ports.sv");
  ASSERT_TRUE(comp.Ok()) << FormatDiags(comp);
  ASSERT_TRUE(comp.design.has_value());
  Kernel k(*comp.design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "T1:11,12,13,14|f7,e6\nT4:50|a5|25\n");
}

TEST(SvppIeeeEditionsTest, IrCacheV6LosslessRoundTripGatesStructLocalparamsAndSha256) {
  // 1. Streaming SHA-256 NIST test vectors (empty, single-block, multi-block).
  EXPECT_EQ(svpp::sim::ComputeSha256Hex(""),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(svpp::sim::ComputeSha256Hex("abc"),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(svpp::sim::ComputeSha256Hex("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhi"
                                        "jklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"),
            "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");

  // 2. Full compiled design with gate primitives, packed struct fields, localparams, shortreal fn.
  constexpr std::string_view kSv = R"sv(
module top;
  localparam int LP_SEED = 42;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pair_t;

  logic a, b;
  wire y_and, y_or, y_buf;
  and g_and(y_and, a, b);
  or  g_or(y_or, a, b);
  buf g_buf(y_buf, y_and);

  pair_t pkt;

  function automatic shortreal add_sr(input shortreal x, input shortreal y);
    return x + y;
  endfunction

  initial begin
    a = 1'b1; b = 1'b0;
    pkt = '{hi: 8'hAB, lo: 8'hCD};
    #1;
    $display("G0:%b%b%b P:%02h_%02h LP:%0d SR:%0.1f",
             y_and, y_or, y_buf, pkt.hi, pkt.lo, LP_SEED, add_sr(1.5, 2.0));
    b = 1'b1;
    #1;
    $display("G1:%b%b%b", y_and, y_or, y_buf);
    $finish;
  end
endmodule
)sv";

  auto comp = CompileSv(kSv, "ircache_v6_roundtrip.sv");
  ASSERT_TRUE(comp.Ok()) << FormatDiags(comp);
  ASSERT_TRUE(comp.design.has_value());

  // Enrich synthetic metadata fields also preserved by schema v6 (without disturbing live nets).
  svpp::ir::SimDesign design = std::move(*comp.design);
  ASSERT_FALSE(design.signals.empty());
  design.signals[0].is_user_nettype = true;
  design.nets.push_back(svpp::ir::SimNet{
      .id = svpp::NetId(static_cast<uint32_t>(design.nets.size())),
      .signal = design.signals[0].id,
      .kind = svpp::NetKind::kWire,
      .width = 1u,
      .is_real = false,
      .resolution_fn = 77u,
      .drivers = {},
  });
  design.arrays.push_back(svpp::ir::SimArray{
      .id = svpp::ArrayId(static_cast<uint32_t>(design.arrays.size())),
      .scope = svpp::ScopeId(0u),
      .name = "meta_arr",
      .full_path = "top.meta_arr",
      .elem_width = 64u,
      .elem_signed = false,
      .elem_four_state = false,
      .hvl_elem_kind = svpp::ir::HvlKind::kProcess,
      .dims = {svpp::ir::ArrayDimInfo{.left = 0, .right = 1, .count = 2u}},
      .total_elems = 2u,
      .elem_init = svpp::Logic4::Zero(64u, false),
  });
  if (!design.processes.empty() && !design.processes[0].locals.empty()) {
    design.processes[0].locals[0].embedded_handle_offsets = {0u, 64u};
  } else if (!design.processes.empty()) {
    svpp::ir::LocalSlotMeta lm;
    lm.name = "meta_slot";
    lm.embedded_handle_offsets = {0u, 64u};
    design.processes[0].locals.push_back(std::move(lm));
  }

  Kernel k_orig(design);
  auto r_orig = k_orig.Run();
  ASSERT_TRUE(r_orig.has_value()) << r_orig.error().message;
  EXPECT_EQ(r_orig->stdout_text, "G0:010 P:ab_cd LP:42 SR:3.5\nG1:111\n");

  const std::filesystem::path cache_path =
      std::filesystem::temp_directory_path() / "svpp_ircache_v6_lossless_test.svir";
  std::error_code ec;
  std::filesystem::remove(cache_path, ec);

  const std::string fp = svpp::sim::ComputeSha256Hex(kSv);
  auto saved = svpp::sim::SaveSimDesignCache(design, cache_path, fp);
  ASSERT_TRUE(saved.has_value()) << saved.error().message;
  EXPECT_EQ(saved->schema_version, svpp::sim::kIrCacheSchemaVersion);

  svpp::sim::IrCacheMetadata loaded_meta;
  auto loaded = svpp::sim::LoadSimDesignCache(cache_path, fp, &loaded_meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  EXPECT_EQ(loaded_meta.schema_version, svpp::sim::kIrCacheSchemaVersion);
  EXPECT_EQ(loaded_meta.content_sha256, saved->content_sha256);

  // Verify all previously dropped fields survived round-trip.
  bool saw_gate = false;
  for (const auto& p : loaded->processes) {
    if (p.kind == svpp::ir::SimProcessKind::kGatePrimitive) {
      EXPECT_TRUE(p.gate_spec.has_value());
      saw_gate = true;
    }
  }
  EXPECT_TRUE(saw_gate);

  const auto pkt_id = loaded->FindSignal("top.pkt");
  ASSERT_TRUE(pkt_id.has_value());
  const auto pkt_fields = loaded->signals[pkt_id->Index()].StructFields();
  ASSERT_EQ(pkt_fields.size(), 2u);
  EXPECT_EQ(pkt_fields[0].name, "hi");
  EXPECT_EQ(pkt_fields[1].name, "lo");
  EXPECT_TRUE(loaded->signals[0].is_user_nettype);

  ASSERT_FALSE(loaded->scopes.empty());
  bool saw_lp = false;
  for (const auto& [name, val] : loaded->scopes[0].localparams) {
    if (name == "LP_SEED") {
      EXPECT_EQ(val.ToU64().value_or(0u), 42u);
      saw_lp = true;
    }
  }
  EXPECT_TRUE(saw_lp);

  ASSERT_FALSE(loaded->arrays.empty());
  EXPECT_EQ(loaded->arrays.back().hvl_elem_kind, svpp::ir::HvlKind::kProcess);
  ASSERT_FALSE(loaded->nets.empty());
  EXPECT_EQ(loaded->nets.back().resolution_fn, std::optional<uint32_t>(77u));
  bool saw_shortreal_sub = false;
  for (const auto& sub : loaded->subprograms) {
    if (sub.full_path.find("add_sr") != std::string::npos) {
      EXPECT_TRUE(sub.return_is_shortreal);
      ASSERT_EQ(sub.args.size(), 2u);
      EXPECT_TRUE(sub.args[0].is_shortreal);
      saw_shortreal_sub = true;
    }
  }
  EXPECT_TRUE(saw_shortreal_sub);
  EXPECT_EQ(loaded->processes[0].locals[0].embedded_handle_offsets,
            (std::vector<uint32_t>{0u, 64u}));

  // Reloaded design simulates identically to original.
  Kernel k_cached(*loaded);
  auto r_cached = k_cached.Run();
  ASSERT_TRUE(r_cached.has_value()) << r_cached.error().message;
  EXPECT_EQ(r_cached->stdout_text, r_orig->stdout_text);
  EXPECT_EQ(k_cached.State(), k_orig.State());

  // Tamper check fails SHA-256 verification.
  {
    std::fstream fs(cache_path, std::ios::binary | std::ios::in | std::ios::out);
    ASSERT_TRUE(fs.is_open());
    fs.seekg(-1, std::ios::end);
    char last = 0;
    fs.read(&last, 1);
    last ^= 0x01;
    fs.seekp(-1, std::ios::end);
    fs.write(&last, 1);
  }
  EXPECT_FALSE(svpp::sim::LoadSimDesignCache(cache_path, fp).has_value());
  std::filesystem::remove(cache_path, ec);
}

TEST(SvppIeeeEditionsTest, UnpackedArrayPortValidationRankShapeAndInoutBounds) {
  // 1. Rank mismatch (`[0:7]` -> `[0:1][0:3]`) must fail elaboration.
  constexpr std::string_view kRankMismatch = R"sv(
module sink2d(input logic [7:0] mat [0:1][0:3]);
endmodule
module top;
  logic [7:0] flat [0:7];
  sink2d u(.mat(flat));
endmodule
)sv";
  EXPECT_FALSE(CompileSv(kRankMismatch, "arr_rank_mismatch.sv").Ok());

  // 2. Same rank & total elements, different per-dimension shape (`[0:3][0:1]` -> `[0:1][0:3]`).
  constexpr std::string_view kShapeMismatch = R"sv(
module sink2d(input logic [7:0] mat [0:1][0:3]);
endmodule
module top;
  logic [7:0] transposed [0:3][0:1];
  sink2d u(.mat(transposed));
endmodule
)sv";
  EXPECT_FALSE(CompileSv(kShapeMismatch, "arr_shape_mismatch.sv").Ok());

  // 3. `inout` unpacked array with shifted bounds (`[1:4]` -> `[0:3]`) must be rejected.
  constexpr std::string_view kInoutShifted = R"sv(
module bidi_sub(inout wire [7:0] p [0:3]);
endmodule
module top;
  wire [7:0] bus [1:4];
  bidi_sub u(.p(bus));
endmodule
)sv";
  EXPECT_FALSE(CompileSv(kInoutShifted, "arr_inout_shifted.sv").Ok());

  // 4. `inout` unpacked array with reversed bounds (`[3:0]` -> `[0:3]`) must be rejected.
  constexpr std::string_view kInoutReversed = R"sv(
module bidi_sub(inout wire [7:0] p [0:3]);
endmodule
module top;
  wire [7:0] bus [3:0];
  bidi_sub u(.p(bus));
endmodule
)sv";
  EXPECT_FALSE(CompileSv(kInoutReversed, "arr_inout_reversed.sv").Ok());

  // 5. `input`/`output` unpacked arrays with shifted & reversed bounds map left-to-right cleanly.
  constexpr std::string_view kInOutBoundsMap = R"sv(
module copy_arr(
  input  logic [7:0] a [0:3],
  output logic [7:0] b [0:3]
);
  always_comb begin
    for (int i = 0; i < 4; i++) b[i] = a[i];
  end
endmodule

module top;
  logic [7:0] src [1:4];
  logic [7:0] dst [3:0];
  copy_arr u(.a(src), .b(dst));
  initial begin
    src[1] = 8'h11; src[2] = 8'h22; src[3] = 8'h33; src[4] = 8'h44;
    #1;
    $display("MAP:%02h,%02h,%02h,%02h", dst[3], dst[2], dst[1], dst[0]);
    $finish;
  end
endmodule
)sv";
  auto comp = CompileSv(kInOutBoundsMap, "arr_inout_bounds_map.sv");
  ASSERT_TRUE(comp.Ok()) << FormatDiags(comp);
  ASSERT_TRUE(comp.design.has_value());
  Kernel k(*comp.design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "MAP:11,22,33,44\n");
}

TEST(SvppIeeeEditionsTest, IrCacheV7FullHvlUvmCrvCovSvaRoundTrip) {
  constexpr std::string_view kSv = R"sv(
package cache_v7_pkg;
  typedef enum logic [1:0] {
    OP_RD  = 2'd0,
    OP_WR  = 2'd1,
    OP_CFG = 2'd2,
    OP_NOP = 2'd3
  } op_e;

  class BaseTxn;
    static int created_count = 0;
    rand logic [7:0] addr;
    rand logic [1:0] op_bits;
    rand bit [3:0]   payload [0:3];
    int              hist[$];
    int              lut[string];

    constraint c_addr {
      addr inside {[8'h10:8'h1F], 8'h40};
    }
    constraint c_op {
      op_bits dist { 2'd0 := 3, 2'd1 := 3, [2'd2:2'd3] :/ 2 };
    }
    constraint c_payload {
      foreach (payload[i]) {
        payload[i] inside {[4'd1:4'd9]};
      }
    }

    function new();
      created_count = created_count + 1;
    endfunction

    virtual function int score();
      return int'(addr) + int'(op_bits);
    endfunction
  endclass

  class ExtTxn extends BaseTxn;
    int bonus;
    function new(int b);
      super.new();
      bonus = b;
    endfunction
    virtual function int score();
      return super.score() + bonus;
    endfunction
  endclass
endpackage

module top;
  import cache_v7_pkg::*;

  logic clk = 1'b0;
  logic req = 1'b0;
  logic ack = 1'b0;
  op_e  cur_op = OP_RD;
  logic [1:0] cov_op = 2'd0;
  logic [3:0] cov_tag = 4'd0;

  always #5 clk = ~clk;

  a_req_ack: assert property (@(posedge clk) req |=> ack);

  covergroup cg_txn;
    cp_op: coverpoint cov_op {
      bins rd  = {2'd0};
      bins wr  = {2'd1};
      bins cfg = {2'd2};
      bins nop = {2'd3};
    }
    cp_tag: coverpoint cov_tag {
      bins lo = {[4'd0:4'd3]};
      bins hi = {[4'd4:4'd7]};
    }
    cx_op_tag: cross cp_op, cp_tag;
  endgroup

  function automatic int fold_sum(input int a, input int b);
    return a * 3 + b;
  endfunction

  initial begin
    ExtTxn ext;
    BaseTxn base_h;
    cg_txn cg;
    int psum;
    int ok_r;

    cg = new();
    ext = new(100);
    base_h = ext;
    ext.lut["alpha"] = 17;
    ext.lut["beta"] = 25;

    for (int iter = 0; iter < 4; iter = iter + 1) begin
      ok_r = ext.randomize() with { addr inside {[8'h10:8'h1F]}; };
      ext.hist.push_back(base_h.score());
      cur_op = op_e'(ext.op_bits);
      cov_op = ext.op_bits;
      cov_tag = ext.payload[0][2:0];
      cg.sample();

      psum = int'(ext.payload[0]) + int'(ext.payload[1]) +
             int'(ext.payload[2]) + int'(ext.payload[3]);
      $display("IT%0d:ok=%0d addr=%02h op=%s score=%0d psum=%0d fold=%0d qsz=%0d lut=%0d,%0d cnt=%0d",
               iter, ok_r, ext.addr, cur_op.name(), base_h.score(), psum,
               fold_sum(iter, ext.lut["alpha"]), ext.hist.size(),
               ext.lut["alpha"], ext.lut["beta"], BaseTxn::created_count);

      @(negedge clk);
      req = 1'b1;
      ack = 1'b0;
      @(negedge clk);
      req = 1'b0;
      ack = 1'b1;
    end
    @(posedge clk);
    @(posedge clk);
    $display("DONE");
    $finish;
  end
endmodule
)sv";

  auto comp = CompileSv(kSv, "ircache_v7_full_hvl.sv", LrmEdition::kSv2023, EditionPolicy::All(),
                        /*enable_crv=*/true, /*enable_coverage=*/true);
  ASSERT_TRUE(comp.Ok()) << FormatDiags(comp);
  ASSERT_TRUE(comp.design.has_value());
  const svpp::ir::SimDesign& orig = *comp.design;

  EXPECT_FALSE(orig.enums.empty());
  EXPECT_GE(orig.classes.size(), 2u);
  EXPECT_FALSE(orig.constraint_classes.empty());
  EXPECT_FALSE(orig.covergroups.empty());
  EXPECT_FALSE(orig.assertions.empty());

  const std::filesystem::path cache1 =
      std::filesystem::temp_directory_path() / "svpp_ircache_v7_full_hvl_1.ircache";
  const std::filesystem::path cache2 =
      std::filesystem::temp_directory_path() / "svpp_ircache_v7_full_hvl_2.ircache";
  std::error_code ec;
  std::filesystem::remove(cache1, ec);
  std::filesystem::remove(cache2, ec);

  const std::string fp = svpp::sim::ComputeSha256Hex(kSv);
  auto saved1 = svpp::sim::SaveSimDesignCache(orig, cache1, fp);
  ASSERT_TRUE(saved1.has_value()) << saved1.error().message;
  EXPECT_EQ(saved1->schema_version, svpp::sim::kIrCacheSchemaVersion);

  svpp::sim::IrCacheMetadata loaded_meta;
  auto loaded = svpp::sim::LoadSimDesignCache(cache1, fp, &loaded_meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  EXPECT_EQ(loaded_meta.schema_version, svpp::sim::kIrCacheSchemaVersion);
  EXPECT_EQ(loaded_meta.content_sha256, saved1->content_sha256);

  // Deterministic design hash and second-save SHA-256 digest!
  EXPECT_EQ(svpp::frontend::ComputeSimDesignHash(*loaded),
            svpp::frontend::ComputeSimDesignHash(orig));
  auto saved2 = svpp::sim::SaveSimDesignCache(*loaded, cache2, fp);
  ASSERT_TRUE(saved2.has_value()) << saved2.error().message;
  EXPECT_EQ(saved2->content_sha256, saved1->content_sha256);

  std::filesystem::remove(cache1, ec);
  std::filesystem::remove(cache2, ec);

  auto run_design = [](const svpp::ir::SimDesign& d, std::string& cov_report_out) {
    svpp::sim::RunOptions ropts;
    ropts.max_time = 10000u;
    ropts.prng_seed = 42u;
    Kernel k(d, ropts);
#ifdef SVPP_HAS_CRAVE
    auto solver = svpp::crave_adapter::CreateCraveSolver({.seed = 42u});
    k.SetConstraintSolver(solver.get());
#endif
#ifdef SVPP_HAS_FC4SC
    auto cov = svpp::fc4sc_adapter::CreateFc4scCollector();
    k.SetCoverageCollector(cov.get());
#endif
    auto rr = k.Run();
#ifdef SVPP_HAS_FC4SC
    if (cov != nullptr) {
      cov_report_out = svpp::fc4sc_adapter::FormatCoverageReportText(cov->BuildReport());
    }
#else
    cov_report_out.clear();
#endif
    return rr;
  };

  std::string orig_cov_report;
  std::string cached_cov_report;
  auto r_orig = run_design(orig, orig_cov_report);
  auto r_cached = run_design(*loaded, cached_cov_report);
  ASSERT_TRUE(r_orig.has_value()) << r_orig.error().message;
  ASSERT_TRUE(r_cached.has_value()) << r_cached.error().message;

  EXPECT_NE(r_orig->stdout_text.find("DONE\n"), std::string::npos) << r_orig->stdout_text;
  EXPECT_EQ(r_cached->stdout_text, r_orig->stdout_text);
  EXPECT_EQ(cached_cov_report, orig_cov_report);
#ifdef SVPP_HAS_FC4SC
  EXPECT_NE(orig_cov_report.find("cg_txn"), std::string::npos) << orig_cov_report;
#endif
  EXPECT_GT(r_orig->assertions_passed, 0u);
  EXPECT_EQ(r_cached->assertions_passed, r_orig->assertions_passed);
  EXPECT_EQ(r_cached->assertions_failed, r_orig->assertions_failed);
}

TEST(SvppIeeeEditionsTest, IrCacheV7AliasDpiStreamArrayMethodFormatPrintVarInitAndHash) {
  constexpr std::string_view kSv = R"sv(
module port_adder(
  input  logic [7:0] a_in,
  output logic [7:0] y_out
);
  always_comb y_out = a_in + 8'd5;
endmodule

module top;
  typedef enum logic [1:0] {
    M_IDLE = 2'd0,
    M_RUN  = 2'd1,
    M_DONE = 2'd2
  } mode_e;

  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pair_t;

  export "DPI-C" function sv_export_inc;
  function automatic int sv_export_inc(input int x);
    return x + 1;
  endfunction

  logic [7:0] drv_a;
  logic [7:0] res_y;
  port_adder u_add(.a_in(drv_a), .y_out(res_y));

  int init_v = 7;
  mode_e m;
  pair_t pkt;
  int vals [0:3];
  int found[$];
  logic [7:0] b0, b1, b2, b3;
  logic [7:0] u0, u1, u2, u3;
  logic [31:0] packed_w;
  logic [31:0] swapped_w;

  initial begin
    drv_a = 8'd20;
    m = M_RUN;
    pkt = '{hi: 8'h12, lo: 8'h34};
    vals[0] = 10;
    vals[1] = 20;
    vals[2] = 30;
    vals[3] = 40;

    b0 = 8'hAA; b1 = 8'hBB; b2 = 8'hCC; b3 = 8'hDD;
    packed_w = {>>{b0, b1, b2, b3}};
    swapped_w = {<<8{packed_w}};
    {<<8{u0, u1, u2, u3}} = 32'h1122_3344;

    found = vals.find_first with (item > 15);
    #1;
    $display("ALIAS=%0d DPI=%0d INIT=%0d", res_y, sv_export_inc(41), init_v);
    $display("STRM=%08h,%08h,%02h,%02h,%02h,%02h", packed_w, swapped_w, u0, u1, u2, u3);
    $display("ARRM=%0d,%0d,%0d", vals.sum(), vals.sum with (item * 2), found[0]);
    $display("FMT=%p|%p|%p", m, pkt, vals);
    $finish;
  end
endmodule
)sv";

  auto comp = CompileSv(kSv, "ircache_v7_alias_dpi_stream_fmt.sv");
  ASSERT_TRUE(comp.Ok()) << FormatDiags(comp);
  ASSERT_TRUE(comp.design.has_value());
  const svpp::ir::SimDesign& orig = *comp.design;

  ASSERT_FALSE(orig.signal_aliases.empty());
  ASSERT_TRUE(orig.FindSignalAlias("top.u_add.a_in").has_value());
  ASSERT_TRUE(orig.FindSignalAlias("top.u_add.y_out").has_value());
  ASSERT_FALSE(orig.dpi_exports.empty());
  EXPECT_EQ(orig.dpi_exports[0].c_name, "sv_export_inc");

  const std::filesystem::path cache_path =
      std::filesystem::temp_directory_path() / "svpp_ircache_v7_alias_dpi_stream_fmt.ircache";
  std::error_code ec;
  std::filesystem::remove(cache_path, ec);

  const std::string fp = svpp::sim::ComputeSha256Hex(kSv);
  auto saved = svpp::sim::SaveSimDesignCache(orig, cache_path, fp);
  ASSERT_TRUE(saved.has_value()) << saved.error().message;

  auto loaded = svpp::sim::LoadSimDesignCache(cache_path, fp);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;

  EXPECT_EQ(loaded->signal_aliases.size(), orig.signal_aliases.size());
  EXPECT_EQ(loaded->FindSignalAlias("top.u_add.a_in"), orig.FindSignalAlias("top.u_add.a_in"));
  EXPECT_EQ(loaded->FindSignal("top.u_add.a_in"), orig.FindSignal("top.u_add.a_in"));
  EXPECT_EQ(loaded->FindSignalAlias("top.u_add.y_out"), orig.FindSignalAlias("top.u_add.y_out"));
  EXPECT_EQ(loaded->FindSignal("top.u_add.y_out"), orig.FindSignal("top.u_add.y_out"));
  ASSERT_EQ(loaded->dpi_exports.size(), orig.dpi_exports.size());
  EXPECT_EQ(loaded->dpi_exports[0].c_name, orig.dpi_exports[0].c_name);
  EXPECT_EQ(loaded->dpi_exports[0].sv_name, orig.dpi_exports[0].sv_name);
  EXPECT_EQ(loaded->dpi_exports[0].subprogram_id, orig.dpi_exports[0].subprogram_id);
  EXPECT_EQ(svpp::frontend::ComputeSimDesignHash(*loaded),
            svpp::frontend::ComputeSimDesignHash(orig));

  Kernel k_orig(orig);
  auto r_orig = k_orig.Run();
  ASSERT_TRUE(r_orig.has_value()) << r_orig.error().message;
  Kernel k_loaded(*loaded);
  auto r_loaded = k_loaded.Run();
  ASSERT_TRUE(r_loaded.has_value()) << r_loaded.error().message;
  EXPECT_EQ(r_loaded->stdout_text, r_orig->stdout_text);
  EXPECT_NE(r_orig->stdout_text.find("ALIAS=25 DPI=42 INIT=7\n"), std::string::npos)
      << r_orig->stdout_text;
  EXPECT_NE(r_orig->stdout_text.find("STRM=aabbccdd,ddccbbaa,44,33,22,11\n"), std::string::npos)
      << r_orig->stdout_text;
  EXPECT_NE(r_orig->stdout_text.find("ARRM=100,200,20\n"), std::string::npos)
      << r_orig->stdout_text;
  EXPECT_NE(r_orig->stdout_text.find("FMT=M_RUN|"), std::string::npos) << r_orig->stdout_text;

  // Verify `SimProcess::is_var_init` round-trips and `ComputeSimDesignHash` reflects all new
  // fields (`timescale`, `scopes`, `subprograms`, `dpi_exports`, `is_var_init`).
  const uint64_t base_hash = svpp::frontend::ComputeSimDesignHash(*loaded);
  {
    svpp::ir::SimDesign mutated;
    mutated.timescale = loaded->timescale;
    mutated.scopes = loaded->scopes;
    mutated.dpi_exports = loaded->dpi_exports;
    mutated.processes.push_back(svpp::ir::SimProcess{
        .id = svpp::ProcessId(0u),
        .scope = svpp::ScopeId(0u),
        .kind = svpp::ir::SimProcessKind::kInitial,
        .is_var_init = true,
    });
    const uint64_t h_true = svpp::frontend::ComputeSimDesignHash(mutated);
    const std::filesystem::path vi_path =
        std::filesystem::temp_directory_path() / "svpp_ircache_v7_var_init.ircache";
    ASSERT_TRUE(svpp::sim::SaveSimDesignCache(mutated, vi_path, "var_init_fp").has_value());
    auto vi_loaded = svpp::sim::LoadSimDesignCache(vi_path, "var_init_fp");
    std::filesystem::remove(vi_path, ec);
    ASSERT_TRUE(vi_loaded.has_value()) << vi_loaded.error().message;
    ASSERT_EQ(vi_loaded->processes.size(), 1u);
    EXPECT_TRUE(vi_loaded->processes[0].is_var_init);
    EXPECT_EQ(svpp::frontend::ComputeSimDesignHash(*vi_loaded), h_true);
    vi_loaded->processes[0].is_var_init = false;
    EXPECT_NE(svpp::frontend::ComputeSimDesignHash(*vi_loaded), h_true);
  }
  {
    const auto orig_prec = loaded->timescale.precision_exp;
    loaded->timescale.precision_exp = orig_prec - 3;
    EXPECT_NE(svpp::frontend::ComputeSimDesignHash(*loaded), base_hash);
    loaded->timescale.precision_exp = orig_prec;

    ASSERT_FALSE(loaded->scopes.empty());
    loaded->scopes[0].is_program = !loaded->scopes[0].is_program;
    EXPECT_NE(svpp::frontend::ComputeSimDesignHash(*loaded), base_hash);
    loaded->scopes[0].is_program = !loaded->scopes[0].is_program;

    ASSERT_FALSE(loaded->subprograms.empty());
    loaded->subprograms[0].dpi_c_name = "alt_c_sym";
    EXPECT_NE(svpp::frontend::ComputeSimDesignHash(*loaded), base_hash);
    loaded->subprograms[0].dpi_c_name.clear();

    ASSERT_FALSE(loaded->dpi_exports.empty());
    loaded->dpi_exports[0].c_name = "alt_export_sym";
    EXPECT_NE(svpp::frontend::ComputeSimDesignHash(*loaded), base_hash);
  }

  std::filesystem::remove(cache_path, ec);
}

TEST(SvppIeeeEditionsTest, IrCacheV7NegativeCorruptionAndUnsupportedGuards) {
  auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
    for (uint32_t i = 0; i < 4u; ++i) {
      b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  };
  auto push_u64 = [](std::vector<uint8_t>& b, uint64_t v) {
    for (uint32_t i = 0; i < 8u; ++i) {
      b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  };
  auto write_svpk_cache = [&](const std::filesystem::path& path, std::span<const uint8_t> payload,
                              std::span<const uint8_t> trailing_bytes = {}) {
    std::vector<uint8_t> file_bytes;
    file_bytes.reserve(svpp::ir::kIrPackEnvelopeBytes + payload.size() + trailing_bytes.size());
    file_bytes.insert(file_bytes.end(), svpp::ir::kIrPackEnvelopeMagic.begin(),
                      svpp::ir::kIrPackEnvelopeMagic.end());
    push_u64(file_bytes, static_cast<uint64_t>(payload.size()));
    const auto digest = svpp::cache::Blake3Stream::HashBytes(payload);
    file_bytes.insert(file_bytes.end(), digest.bytes.begin(), digest.bytes.end());
    file_bytes.insert(file_bytes.end(), payload.begin(), payload.end());
    file_bytes.insert(file_bytes.end(), trailing_bytes.begin(), trailing_bytes.end());
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(reinterpret_cast<const char*>(file_bytes.data()),
              static_cast<std::streamsize>(file_bytes.size()));
    ASSERT_TRUE(ofs.good());
  };

  auto build_single_scope_payload = [&](std::string_view fp, uint8_t err_handling_byte,
                                        bool with_logic_bomb, bool truncated_logic_words) {
    flatbuffers::FlatBufferBuilder fbb(512);
    const auto fp_off = fbb.CreateString(fp.data(), fp.size());
    const auto hdr = svpp::ir_pack::CreateIrPackHeader(
        fbb, svpp::ir::kIrPackContainerVersion, svpp::sim::kIrCacheSchemaVersion,
        svpp::sim::kIrCacheLayoutFingerprint, fp_off, -9, -9);

    // String pool: 0="", 1="t", 2="bomb"
    const std::vector<uint8_t> sp_blob = {'t', 'b', 'o', 'm', 'b'};
    const std::vector<uint32_t> sp_offs = {0u, 0u, 1u, 5u};
    const auto sp = svpp::ir_pack::CreateStringPoolSection(fbb, fbb.CreateVector(sp_blob),
                                                           fbb.CreateVector(sp_offs));

    flatbuffers::Offset<svpp::ir_pack::Logic4PoolSection> l4_off = 0;
    std::vector<svpp::ir_pack::StrLogicPairFb> lps;
    if (with_logic_bomb) {
      lps.emplace_back(2u, 0u);
      if (truncated_logic_words) {
        // w = 32768 bits -> wc = 1024 words matches WordCount(w), but words pool is empty!
        const std::vector<svpp::ir_pack::Logic4DescFb> entries = {
            svpp::ir_pack::Logic4DescFb(32768u, 0u, 1024u, 0u),
        };
        l4_off = svpp::ir_pack::CreateLogic4PoolSection(
            fbb, fbb.CreateVector(std::vector<uint32_t>{}), fbb.CreateVectorOfStructs(entries));
      } else {
        // 1 GiB width/word-count mismatch (wc = 1 != WordCount(0xFFFF'FF00u)).
        const std::vector<svpp::ir_pack::Logic4DescFb> entries = {
            svpp::ir_pack::Logic4DescFb(0xFFFF'FF00u, 0u, 1u, 0u),
        };
        const std::vector<uint32_t> words = {0u, 0u};
        l4_off = svpp::ir_pack::CreateLogic4PoolSection(fbb, fbb.CreateVector(words),
                                                        fbb.CreateVectorOfStructs(entries));
      }
    }

    const std::vector<svpp::ir_pack::ScopeRowFb> rows = {
        svpp::ir_pack::ScopeRowFb(0u, 0xFFFF'FFFFu, 1u, 1u, 1u, -9, -9, 0u, err_handling_byte, 0u,
                                  0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
                                  static_cast<uint32_t>(lps.size()), 0u, 0u),
    };
    const auto scopes =
        svpp::ir_pack::CreateScopesSection(fbb, fbb.CreateVectorOfStructs(rows), 0, 0, 0, 0, 0, 0,
                                           0, lps.empty() ? 0 : fbb.CreateVectorOfStructs(lps), 0);
    const auto root = svpp::ir_pack::CreateIrPack(fbb, hdr, sp, 0, l4_off, 0, scopes);
    svpp::ir_pack::FinishIrPackBuffer(fbb, root);
    return std::vector<uint8_t>(fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize());
  };

  const std::filesystem::path tmp_path =
      std::filesystem::temp_directory_path() / "svpp_ircache_v7_negative.ircache";
  std::error_code ec;

  // Baseline valid crafted SVPK payload succeeds.
  const std::vector<uint8_t> valid_payload =
      build_single_scope_payload("fp_valid", 0u, false, false);
  write_svpk_cache(tmp_path, valid_payload);
  {
    auto ok = svpp::sim::LoadSimDesignCache(tmp_path, "fp_valid");
    ASSERT_TRUE(ok.has_value()) << ok.error().message;
    ASSERT_EQ(ok->scopes.size(), 1u);
    EXPECT_TRUE(ok->FindScope("t").has_value());
  }

  // (a) Out-of-range enum byte (`IpErrorHandling = 0xFF`).
  write_svpk_cache(tmp_path, build_single_scope_payload("fp_bad_enum", 0xFFu, false, false));
  {
    auto bad = svpp::sim::LoadSimDesignCache(tmp_path, "fp_bad_enum");
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().code, svpp::ErrorCode::kIo);
  }

  // (b1) Crafted `Logic4` width/word-count mismatch (would have tried ~1 GiB allocation).
  write_svpk_cache(tmp_path, build_single_scope_payload("fp_logic_mismatch", 0u, true, false));
  {
    auto bad = svpp::sim::LoadSimDesignCache(tmp_path, "fp_logic_mismatch");
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().code, svpp::ErrorCode::kIo);
  }

  // (b2) Crafted `Logic4` matching `WordCount(w) == wc` but exceeding remaining pool words.
  write_svpk_cache(tmp_path, build_single_scope_payload("fp_logic_trunc", 0u, true, true));
  {
    auto bad = svpp::sim::LoadSimDesignCache(tmp_path, "fp_logic_trunc");
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().code, svpp::ErrorCode::kIo);
  }

  // (c) Crafted oversized FlatBuffers vector count bomb (500,000 files in tiny payload).
  {
    flatbuffers::FlatBufferBuilder fbb(256);
    const auto hdr = svpp::ir_pack::CreateIrPackHeader(
        fbb, svpp::ir::kIrPackContainerVersion, svpp::sim::kIrCacheSchemaVersion,
        svpp::sim::kIrCacheLayoutFingerprint, fbb.CreateString("fp_count_bomb"), -9, -9);
    const std::vector<uint8_t> sp_blob = {'x'};
    const std::vector<uint32_t> sp_offs = {0u, 0u, 1u};
    const auto sp = svpp::ir_pack::CreateStringPoolSection(fbb, fbb.CreateVector(sp_blob),
                                                           fbb.CreateVector(sp_offs));
    const std::vector<svpp::ir_pack::SourceFileFb> files_vec = {
        svpp::ir_pack::SourceFileFb(0x24681357u, 1u, 0u, 0u, 0u),
    };
    const auto files = svpp::ir_pack::CreateFilesSection(fbb, fbb.CreateVectorOfStructs(files_vec));
    svpp::ir_pack::FinishIrPackBuffer(fbb, svpp::ir_pack::CreateIrPack(fbb, hdr, sp, 0, 0, files));
    std::vector<uint8_t> count_bomb(fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize());
    const std::vector<uint8_t> needle = {0x01u, 0x00u, 0x00u, 0x00u, 0x57u, 0x13u, 0x68u, 0x24u};
    const auto it = std::search(count_bomb.begin(), count_bomb.end(), needle.begin(), needle.end());
    ASSERT_NE(it, count_bomb.end());
    const uint32_t bomb_n = 500'000u;
    for (uint32_t i = 0; i < 4u; ++i) {
      it[static_cast<std::ptrdiff_t>(i)] = static_cast<uint8_t>((bomb_n >> (i * 8u)) & 0xFFu);
    }
    write_svpk_cache(tmp_path, count_bomb);
    auto bad = svpp::sim::LoadSimDesignCache(tmp_path, "fp_count_bomb");
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().code, svpp::ErrorCode::kIo);
  }

  // (d) Trailing unconsumed bytes after valid SVPK envelope.
  {
    const std::vector<uint8_t> trailing_bytes = {0x42u};
    write_svpk_cache(tmp_path, valid_payload, trailing_bytes);
    auto bad = svpp::sim::LoadSimDesignCache(tmp_path, "fp_valid");
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().code, svpp::ErrorCode::kIo);
  }

  // (d2) Legacy SVIR\x02 file magic must be rejected cleanly.
  {
    std::vector<uint8_t> legacy = {'S', 'V', 'I', 'R', 0x02, 0x00, 0x00, 0x00};
    push_u32(legacy, svpp::sim::kIrCacheSchemaVersion);
    push_u64(legacy, 0u);
    legacy.resize(legacy.size() + 36u, 0u);
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(reinterpret_cast<const char*>(legacy.data()),
              static_cast<std::streamsize>(legacy.size()));
    ofs.close();
    auto bad = svpp::sim::LoadSimDesignCache(tmp_path, "fp_valid");
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().code, svpp::ErrorCode::kIo);
  }

  // (e) `.ircache` v17 natively serializes and round-trips `gls.udp_defs` and `gate_switch`.
  {
    svpp::ir::SimDesign udp_design;
    udp_design.gls.udp_defs.push_back(svpp::ir::UdpDefIR{.name = "u_comb"});
    ASSERT_TRUE(udp_design.gls.Empty());
    auto res = svpp::sim::SaveSimDesignCache(udp_design, tmp_path, "fp_udp");
    ASSERT_TRUE(res.has_value()) << res.error().message;
    auto loaded = svpp::sim::LoadSimDesignCache(tmp_path, "fp_udp");
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
    ASSERT_EQ(loaded->gls.udp_defs.size(), 1u);
    EXPECT_EQ(loaded->gls.udp_defs[0].name, "u_comb");
  }
  {
    svpp::ir::SimDesign sw_design;
    sw_design.gate_switch.pulls.push_back(
        svpp::ir::PullPrimitiveIR{.is_pullup = true, .inst_name = "u_pu"});
    ASSERT_TRUE(sw_design.gate_switch.HasActiveFeatures());
    auto res = svpp::sim::SaveSimDesignCache(sw_design, tmp_path, "fp_sw");
    ASSERT_TRUE(res.has_value()) << res.error().message;
    auto loaded = svpp::sim::LoadSimDesignCache(tmp_path, "fp_sw");
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
    ASSERT_EQ(loaded->gate_switch.pulls.size(), 1u);
    EXPECT_TRUE(loaded->gate_switch.pulls[0].is_pullup);
    EXPECT_EQ(loaded->gate_switch.pulls[0].inst_name, "u_pu");
  }

  std::filesystem::remove(tmp_path, ec);
}

}  // namespace
