// =============================================================================
// tests/sim/svpp_ieee_editions_test.cpp — IEEE 1800-2005 through IEEE 1800-2023
//                                         EditionPolicy, Frontend & Sim Suite
// =============================================================================

#include <gtest/gtest.h>

#include <sstream>
#include <string>
#include <string_view>

#include "sv/sema/design_index.hpp"
#include "sv/sema/type_resolver.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/crv_port.hpp"
#include "svpp/sim/kernel.hpp"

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
  EXPECT_TRUE(result.design->signal_by_path.contains("top.g[0].local_net"));
  EXPECT_TRUE(result.design->signal_by_path.contains("top.g[1].local_net"));
  EXPECT_FALSE(result.design->signal_by_path.contains("top.local_net"));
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

}  // namespace
