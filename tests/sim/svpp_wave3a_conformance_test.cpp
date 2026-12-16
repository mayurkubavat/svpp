// Copyright (c) 2026 Mayur Kubavat. All rights reserved.
// Wave 3A IEEE 1800-2023 / IEEE 1800.2 / IEEE 1666.1 (UVM-MS) Conformance Closure Suite.
// Closes:
//   - Part A Bug #1: IEEE 1800-2023 §23.8 / Verilog-AMS §6.8 upward subprogram OOMR
//   - Part A Bug #2: `real` class constructor/method args, `real` class fields, %f, $rtoi
//   - SV-5.9-TRIPLE-QUOTE, SV-6.7.1-TWO-STATE-NET-NEG, SV-6.21-IMPLICIT-STATIC-INIT(+NEG),
//     SV-7.2.2-UNPACKED-STRUCT-DEFAULT(+NEG), SV-7.8-AGGREGATE-ASSOC-QUEUE,
//     SV-9.2.2.4-ALWAYS-FF-MULTIDRIVER-NEG, SV-12.7.3-FOREACH-MULTIDIM-NEG,
//     SV-14.12-DEFAULT-CLOCKING-NEG, SV-20-UTILITY-SYSTASKS, SV-34-PROTECT-ENVELOPE,
//     UVM-8-CALLBACKS-VISITORS, AMS1666_1-10 (UVM-MS bridge upward OOMR + real proxy).

#include <gtest/gtest.h>

#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::frontend::CompileOptions;
using svpp::frontend::CompileResult;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;

CompileResult CompileSv(std::string_view src, std::string_view filename) {
  CompileOptions opts;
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

CompileResult CompileWithUvm(std::string_view src, std::string_view filename,
                             bool with_uvm_ms = false) {
  const std::filesystem::path share_dir(SVPP_SHARE_DIR);
  const std::filesystem::path uvm_dir = share_dir / "uvm";
  const std::filesystem::path uvm_ms_dir = share_dir / "uvm-ms";

  CompileOptions opts;
  opts.features.enable_crv = true;
  opts.features.enable_coverage = true;
  opts.include_dirs.push_back(uvm_dir);
  if (with_uvm_ms) {
    opts.include_dirs.push_back(uvm_ms_dir);
  }

  std::string combined;
  combined += "`include \"uvm_pkg.sv\"\n";
  if (with_uvm_ms) {
    combined += "`include \"uvm_ms_pkg.sv\"\n";
  }
  combined += src;
  return svpp::frontend::CompileStringWithDiagnostics(std::string(filename), std::move(combined),
                                                      opts);
}

// -----------------------------------------------------------------------------
// Part A Bug #1: IEEE 1800-2023 §23.8 / Verilog-AMS §6.8 Upward Subprogram OOMR
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, UpwardSubprogramOomrResolution) {
  constexpr const char* kSrc = R"sv(
module leaf;
  initial begin
    parent_log(11);
    parent_mod.parent_log(22);
    top.u_parent.parent_log(33);
    $display("SUM=%0d GP=%0d", parent_add(15, 27), gp_scale(6));
    $finish;
  end
endmodule

module parent_mod;
  function void parent_log(int v);
    $display("PLOG=%0d", v);
  endfunction
  function int parent_add(int a, int b);
    return a + b;
  endfunction
  leaf u_leaf();
endmodule

module top;
  function int gp_scale(int x);
    return x * 10;
  endfunction
  parent_mod u_parent();
endmodule
)sv";

  auto res = CompileSv(kSrc, "wave3a_upward_oomr.sv");
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  Kernel k(*res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "PLOG=11\nPLOG=22\nPLOG=33\nSUM=42 GP=60\n");
}

// -----------------------------------------------------------------------------
// Part A Bug #2: `real` class constructor/method args, fields, %f, $rtoi
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, RealClassMethodArgsFieldsDisplayAndRtoi) {
  constexpr const char* kSrc = R"sv(
class analog_box;
  real r;
  function new(real init_r = 0.0);
    this.r = init_r;
  endfunction
  function void set_r(input real v);
    this.r = v;
  endfunction
  function real get_r();
    return this.r;
  endfunction
  function real mul_r(input real a, input real b);
    return a * b;
  endfunction
  function real return_int_promoted(int n);
    return n;
  endfunction
endclass

class derived_box extends analog_box;
  real r2;
  function void set_both(input real a, input real b);
    set_r(a);
    r2 = b;
  endfunction
endclass

module top;
  analog_box b;
  derived_box d;
  real prod, prom;
  initial begin
    b = new(1.25);
    $display("CTOR=%.3f/%.3f gt=%0d rtoi=%0d", b.r, b.get_r(), (b.r > 1.24), $rtoi(b.r));
    b.set_r(2.5);
    $display("SET=%.3f/%.3f gt=%0d rtoi=%0d", b.r, b.get_r(), (b.r > 2.49), $rtoi(b.r));
    b.r = 3.75;
    $display("DIR=%.3f/%.3f gt=%0d rtoi=%0d", b.r, b.get_r(), (b.r > 3.74), $rtoi(b.r));
    prod = b.mul_r(2.5, 4.0);
    prom = b.return_int_promoted(7);
    $display("MUL=%.3f PROM=%.2f rtoi=%0d", prod, prom, $rtoi(prod));
    d = new();
    d.set_both(2, 3.5);
    $display("DERIVED r=%.3f r2=%.3f", d.r, d.r2);
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "wave3a_real_class.sv");
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  Kernel k(*res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text,
            "CTOR=1.250/1.250 gt=1 rtoi=1\n"
            "SET=2.500/2.500 gt=1 rtoi=2\n"
            "DIR=3.750/3.750 gt=1 rtoi=3\n"
            "MUL=10.000 PROM=7.00 rtoi=10\n"
            "DERIVED r=2.000 r2=3.500\n");
}

TEST(SvppWave3aTest, FixedPatternsRejectIncorrectLengthsAtEachLevel) {
  for (const char* body :
       {"pair_t p[1:0] = '{0,0,1,1};", "pair_t p[1:0] = '{0,1};", "pair_t p[1:0] = '{0:0,1:1};",
        "pair_t p[1:0]; initial p = '{0,0,1,1};", "pair_t p[1:0] = '{'{1,2}};",
        "pair_t p[1:0] = '{'{1},'{2,3}};", "pair_t p[1:0] = '{'{1,2},'{3,4,5}};",
        "int words[2][2] = '{'{1,2},'{3}};", "int words[2][2]; initial words = '{1,2,3,4};",
        "int words[3] = '{2{6,7}};", "int words[1]; initial words = '{'{1,2}};",
        "int words[2] = '{0:1,0:2,default:0};", "int words[2] = '{2:1,default:0};",
        "int words[2] = '{0:1};"}) {
    SCOPED_TRACE(body);
    const std::string src = std::string("module top; typedef struct { int a; int b; } pair_t;\n") +
                            body + "\nendmodule";
    const auto result = CompileSv(src, "wrong_shape.sv");
    ASSERT_FALSE(result.Ok());
    EXPECT_NE(FormatDiags(result).find("assignment pattern"), std::string::npos)
        << FormatDiags(result);
    EXPECT_NE(FormatDiags(result).find("(L2)"), std::string::npos) << FormatDiags(result);
  }
}

TEST(SvppWave3aTest, FixedPatternsPreserveNestedShapeAndIndexDirection) {
  constexpr const char* kSrc = R"sv(
    module top;
      typedef struct { int a; int b; } pair_t;
      localparam int N = 2;
      pair_t p[2:1] = '{'{10,11},'{20,21}};
      pair_t q[3:4] = '{3:'{a:4,b:5},default:'{6,7}};
      int arr[2:1][3:4] = '{N{'{3,4}}};
      int matrix[2][2] = '{0:'{1,2},default:3};
      logic [7:0] packed_byte[1] = '{{2{4'ha}}};
      initial begin
        $display("decl=%0d %0d %0d %0d",p[2].a,p[2].b,p[1].a,p[1].b);
        $display("key=%0d %0d %0d %0d",q[3].a,q[3].b,q[4].a,q[4].b);
        p = '{N{'{1,2}}};
        $display("repeat=%0d %0d %0d %0d",p[2].a,p[2].b,p[1].a,p[1].b);
        q = '{4:'{2{8}},default:'{7,9}};
        $display("stmt=%0d %0d %0d %0d",q[3].a,q[3].b,q[4].a,q[4].b);
        $display("matrix=%0d %0d %0d %0d",matrix[0][0],matrix[0][1],matrix[1][0],matrix[1][1]);
        $display("dims=%0d %0d %0d %0d byte=%h",
                 arr[2][3],arr[2][4],arr[1][3],arr[1][4],packed_byte[0]);
      end
    endmodule
  )sv";
  auto result = CompileSv(kSrc, "fixed_patterns.sv");
  ASSERT_FALSE(result.diagnostics.HasErrors()) << FormatDiags(result);
  ASSERT_TRUE(result.design.has_value());
  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = 4;
    Kernel kernel(*result.design, opts);
    auto run = kernel.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text,
              "decl=10 11 20 21\nkey=4 5 6 7\nrepeat=1 2 1 2\n"
              "stmt=7 9 8 8\nmatrix=1 2 3 3\ndims=3 4 3 4 byte=aa\n");
  }
}

TEST(SvppWave3aTest, FixedArrayCopiesAndEqualityFollowDeclarationOrder) {
  constexpr const char* kSrc = R"sv(
    module top;
     int src[3:0], dst[0:3];
     int a[2][3][4], b[2][3][4];
     int pos;
     logic x[2], y[2];
     byte signed_bytes[2];
     bit signed [7:0] signed_bits[2];
     initial begin
       signed_bits = '{42,120};
       signed_bytes = signed_bits;
       $display("equiv %0d %0d",signed_bytes[0],signed_bytes[1]);
       src = '{11,22,33,44};
       begin
         bit [7:0] src;
         src = 8'ha5;
         src[1] = 1;
         $display("shadow %h %b",src,src[1]);
       end
       dst = src;
       $display("copy %0d %0d %0d %0d", dst[0],dst[1],dst[2],dst[3]);
       pos = 3;
       dst[1+:3] = src[pos -: 3];
       $display("indexed %0d %0d %0d %0d",dst[0],dst[1],dst[2],dst[3]);
       dst = src;
       dst[1:3] = dst[0:2];
       $display("overlap %0d %0d %0d %0d",dst[0],dst[1],dst[2],dst[3]);
       $display("eq %b %b %b",dst[1:3]==src[3:1],dst[1:3]!=src[3:1],dst==src);
       a[0][2][0]=5; a[0][2][1]=6; a[0][2][2]=7; a[0][2][3]=8;
       b[1][1]=a[0][2];
       $display("sub %0d %0d %0d %0d",b[1][1][0],b[1][1][1],b[1][1][2],b[1][1][3]);
       dst[1:3] <= src[2:0]; #1;
       $display("nba %b",src==dst);
       pos = 0;
       dst[0:1] = src[pos++ +: 2];
       $display("once %0d %0d %0d",pos,dst[0],dst[1]);
       x = '{1'bx,1'b1};
       y = x;
       $display("unknown %b %b",x==y,x===y);
     end
    endmodule
  )sv";
  auto result = CompileSv(kSrc, "arr_views.sv");
  ASSERT_FALSE(result.diagnostics.HasErrors()) << FormatDiags(result);
  ASSERT_TRUE(result.design.has_value());
  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = 4;
    Kernel kernel(*result.design, opts);
    auto run = kernel.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(
        run->stdout_text,
        "equiv 42 120\nshadow a7 1\ncopy 11 22 33 44\nindexed 11 11 22 33\noverlap 11 11 22 33\n"
        "eq 1 0 0\nsub 5 6 7 8\nnba 1\nonce 1 33 44\nunknown x 1\n");
  }
}

TEST(SvppWave3aTest, FixedArrayStructureReplicationPreservesMemberElements) {
  constexpr const char* kSrc = R"sv(
    module top;
      struct {int X,Y,Z;} XYZ = '{3{1}};
      typedef struct {int value;} word_t;
      typedef struct {int a,b[4];} ab_t;
      typedef struct {int a,b[5:2];} desc_t;
      int a,b,c;
      initial begin
        ab_t v1[1:0] [2:0];
        desc_t reverse_order[1];
        repeat (2) begin
          static word_t retained[1] = '{'{3}};
          $display("retained %0d",retained[0].value);
          retained[0].value = 8;
        end
        a = 11; b = 22; c = 33;
        v1 = '{2{'{3{'{a,'{2{b,c}}}}}}};
        reverse_order = '{'{a,'{2{b,c}}}};
        reverse_order[0].b[3] = 44;
        $display("reverse %0d %0d %0d",reverse_order[0].b[5],reverse_order[0].b[3],reverse_order[0].b[2]);
        $display("struct %0d %0d %0d",XYZ.X,XYZ.Y,XYZ.Z);
        $display("nested %0d %0d %0d %0d %0d",v1[1][2].a,v1[0][0].b[0],v1[1][1].b[1],v1[1][0].b[2],v1[0][2].b[3]);
      end
    endmodule
  )sv";
  auto result = CompileSv(kSrc, "arr_repl.sv");
  ASSERT_FALSE(result.diagnostics.HasErrors()) << FormatDiags(result);
  ASSERT_TRUE(result.design.has_value());
  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = 4;
    Kernel kernel(*result.design, opts);
    auto run = kernel.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text,
              "retained 3\nretained 8\nreverse 22 44 33\nstruct 1 1 1\nnested 11 22 33 22 33\n");
  }
}

TEST(SvppWave3aTest, FixedArrayCopiesRejectIncompatibleTypesShapesAndDirections) {
  for (const char* body :
       {"int a[2]; int unsigned b[2]; initial a = b;", "bit a[2]; logic b[2]; initial a = b;",
        "real a[2]; longint b[2]; initial a = b;", "int a[2], b[3]; initial a = b;",
        "int a[2][2], b[4]; initial a = b;", "int a[3:0], b[2]; initial b = a[1:2];",
        "int a[3:0], b[2]; initial b = a[1+:0];"}) {
    SCOPED_TRACE(body);
    const auto result = CompileSv(std::string("module top; ") + body + " endmodule", "shape.sv");
    EXPECT_FALSE(result.Ok());
    EXPECT_NE(FormatDiags(result).find("unpacked array"), std::string::npos) << FormatDiags(result);
  }
}

TEST(SvppWave3aTest, PackedStringDisplayHonorsWidthAndByteOrder) {
  constexpr const char* kSrc = R"sv(
module top;
  bit [111:0] a;
  bit [111:0] b;
  initial begin
    a = "Test";
    b = "TEST";
    $display("<%s>|<%0s>|<%6s>|<%2s>", a, a, a, a);
    $display("<%0s>|<%0s>|<%0s>|<%0s>", {a,b}, 24'b0, 24'h410042, 16'h4100);
    $display("<%0s>|<%0s>|<%s>|<%0s>", 12'h041, 16'b0100000x_0100001z, "ok", 16'h2041);
    $display("mask=%b",16'b0100000x_0100001z);
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "wave3a_display_packed.sv");
  ASSERT_FALSE(res.diagnostics.HasErrors()) << FormatDiags(res);
  ASSERT_TRUE(res.design.has_value());
  Kernel k(*res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text,
            "<          Test>|<Test>|<  Test>|<Test>\n"
            "<Test          TEST>|<>|<A B>|<A >\n"
            "<A>|<@B>|<ok>|< A>\n"
            "mask=0100000x0100001z\n");
}

TEST(SvppWave3aTest, DecimalDisplayRoundsRealValuesInsteadOfPrintingTheirBits) {
  constexpr const char* kSrc = R"sv(
module top;
  real neg;
  initial begin
    neg = -2.5;
    $display("math=%d,%d", $sqrt(9), $log10(100));
    $display("rounded=%0d,%0d,%0d,%0d,%05d", 2.5, neg, 0.5, -0.5, neg);
    $display("zero=%0d,%05d", -0.25, -0.25);
    $display("unchanged=%0.1f,%0d,%0d", neg, $rtoi(neg), -7);
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "wave3a_display_decimal.sv");
  ASSERT_FALSE(res.diagnostics.HasErrors()) << FormatDiags(res);
  ASSERT_TRUE(res.design.has_value());
  Kernel k(*res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text,
            "math=3,2\n"
            "rounded=3,-3,1,-1,-0003\n"
            "zero=0,00000\n"
            "unchanged=-2.5,-2,-7\n");
}

// -----------------------------------------------------------------------------
// SV-5.9-TRIPLE-QUOTE: IEEE 1800-2023 §5.9 triple-quoted multiline strings
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, TripleQuotedMultilineStringLiteral) {
  constexpr const char* kSrc = R"sv(
module top;
  string s1, s2, s3;
  initial begin
    s1 = """line1
line2""";
    s2 = """has "quotes" inside""";
    s3 = "line1\nline2";
    $display("EQ=%0d LEN1=%0d Q=%s", (s1 == s3), s1.len(), s2);
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "wave3a_triple_quote.sv");
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  Kernel k(*res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "EQ=1 LEN1=11 Q=has \"quotes\" inside\n");
}

// -----------------------------------------------------------------------------
// SV-6.7.1-TWO-STATE-NET-NEG: 2-state net rejected, §6.6.7 user nettype allowed
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, TwoStateNetRejectedAndUserNettypeAllowed) {
  constexpr const char* kBadSrc = R"sv(
module top;
  wire int w_int;
  wire bit [7:0] w_bit;
  wire byte w_byte;
endmodule
)sv";
  auto bad = CompileSv(kBadSrc, "wave3a_two_state_net_neg.sv");
  ASSERT_FALSE(bad.Ok());
  EXPECT_NE(FormatDiags(bad).find("2-state"), std::string::npos) << FormatDiags(bad);

  // User-defined nettype (IEEE 1800-2023 §6.6.7) is exempt from §6.7.1 built-in net restriction.
  constexpr const char* kGoodNettype = R"sv(
package nt_pkg;
  nettype int int_nt;
endpackage
module top;
  import nt_pkg::*;
  int_nt bus;
  assign bus = 42;
  initial begin
    #1;
    $display("NT=%0d", bus);
    $finish;
  end
endmodule
)sv";
  auto good = CompileSv(kGoodNettype, "wave3a_user_nettype_pos.sv");
  ASSERT_TRUE(good.Ok()) << FormatDiags(good);
  Kernel k(*good.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "NT=42\n");
}

// -----------------------------------------------------------------------------
// SV-6.21-IMPLICIT-STATIC-INIT & SV-6.21-IMPLICIT-STATIC-INIT-NEG
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, StaticVsAutomaticLifetimeAndImplicitStaticInitRejected) {
  // Positive: explicit `static` persists across activations vs `automatic` re-initializes.
  constexpr const char* kPosSrc = R"sv(
module top;
  function automatic int step_auto();
    automatic int a = 10;
    a = a + 1;
    return a;
  endfunction

  function automatic int step_static_in_auto();
    static int s = 10;
    s = s + 1;
    return s;
  endfunction

  int b_stat, b_auto;
  initial begin
    for (int i = 0; i < 3; i++) begin
      begin
        static int bs = 0;
        automatic int ba = 0;
        bs = bs + 5;
        ba = ba + 5;
        b_stat = bs;
        b_auto = ba;
      end
    end
    $display("AUTO=%0d,%0d STAT=%0d,%0d BLK=%0d,%0d",
             step_auto(), step_auto(),
             step_static_in_auto(), step_static_in_auto(),
             b_stat, b_auto);
    $finish;
  end
endmodule
)sv";
  auto pos = CompileSv(kPosSrc, "wave3a_lifetime_pos.sv");
  ASSERT_TRUE(pos.Ok()) << FormatDiags(pos);
  Kernel k(*pos.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "AUTO=11,11 STAT=11,12 BLK=15,5\n");

  // Negative: implicitly static procedural variable with inline initializer must be rejected.
  constexpr const char* kNegProc = R"sv(
module top;
  initial begin
    int bad_implicit = 5;
    $display("%0d", bad_implicit);
  end
endmodule
)sv";
  auto neg1 = CompileSv(kNegProc, "wave3a_implicit_static_neg1.sv");
  ASSERT_FALSE(neg1.Ok());
  EXPECT_NE(FormatDiags(neg1).find("6.21"), std::string::npos) << FormatDiags(neg1);

  // Negative: non-automatic module function with inline initializer lacking static/automatic.
  constexpr const char* kNegFunc = R"sv(
module top;
  function int f();
    int bad_fn_var = 1;
    return bad_fn_var;
  endfunction
endmodule
)sv";
  auto neg2 = CompileSv(kNegFunc, "wave3a_implicit_static_neg2.sv");
  ASSERT_FALSE(neg2.Ok());
  EXPECT_NE(FormatDiags(neg2).find("6.21"), std::string::npos) << FormatDiags(neg2);

  // Positive exemptions: module-level var, automatic module, for-loop var, class method.
  constexpr const char* kExempt = R"sv(
module automatic auto_mod;
  int mod_var = 7;
  class C;
    function int m();
      int cls_local = 3;
      return cls_local;
    endfunction
  endclass
  initial begin
    int ok_in_auto_mod = 9;
    C c = new();
    int acc = 0;
    for (int i = 0; i < 3; i++) acc += i;
    $display("EXEMPT=%0d,%0d,%0d,%0d", mod_var, ok_in_auto_mod, c.m(), acc);
    $finish;
  end
endmodule
)sv";
  auto ex = CompileSv(kExempt, "wave3a_implicit_static_exempt.sv");
  ASSERT_TRUE(ex.Ok()) << FormatDiags(ex);
  Kernel kx(*ex.design);
  auto rx = kx.Run();
  ASSERT_TRUE(rx.has_value()) << rx.error().Format();
  EXPECT_EQ(rx->stdout_text, "EXEMPT=7,9,3,3\n");
}

// -----------------------------------------------------------------------------
// SV-7.2.2-UNPACKED-STRUCT-DEFAULT & SV-7.2.2-UNPACKED-STRUCT-DEFAULT-NEG
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, UnpackedStructDefaultInitAndPackedUnionRejected) {
  constexpr const char* kPosSrc = R"sv(
module top;
  typedef struct {
    int a = 42;
    logic [7:0] b = 8'hA5;
    logic [3:0] c;
    int d;
  } cfg_t;

  class Holder;
    cfg_t cfg;
  endclass

  cfg_t s_mod;
  cfg_t s_arr[2];
  initial begin
    automatic cfg_t s_loc;
    automatic Holder h = new();
    $display("MOD=%0d/%0h/%b/%0d ARR=%0d/%0h LOC=%0d/%0h CLS=%0d/%0h",
             s_mod.a, s_mod.b, s_mod.c, s_mod.d,
             s_arr[1].a, s_arr[1].b,
             s_loc.a, s_loc.b,
             h.cfg.a, h.cfg.b);
    $finish;
  end
endmodule
)sv";
  auto pos = CompileSv(kPosSrc, "wave3a_unpacked_struct_pos.sv");
  ASSERT_TRUE(pos.Ok()) << FormatDiags(pos);
  Kernel k(*pos.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "MOD=42/a5/xxxx/0 ARR=42/a5 LOC=42/a5 CLS=42/a5\n");

  // Negative 1: packed struct member default initializer rejected.
  constexpr const char* kBadPacked = R"sv(
module top;
  typedef struct packed {
    int a = 1;
    logic [7:0] b;
  } ps_t;
  ps_t p;
endmodule
)sv";
  auto bad_p = CompileSv(kBadPacked, "wave3a_packed_struct_default_neg.sv");
  ASSERT_FALSE(bad_p.Ok());
  EXPECT_NE(FormatDiags(bad_p).find("packed struct"), std::string::npos) << FormatDiags(bad_p);

  // Negative 2: unpacked union member default initializer rejected.
  constexpr const char* kBadUnion = R"sv(
module top;
  typedef union {
    int a = 1;
    logic [31:0] b;
  } u_t;
  u_t u;
endmodule
)sv";
  auto bad_u = CompileSv(kBadUnion, "wave3a_union_default_neg.sv");
  ASSERT_FALSE(bad_u.Ok());
  EXPECT_NE(FormatDiags(bad_u).find("union"), std::string::npos) << FormatDiags(bad_u);
}

// -----------------------------------------------------------------------------
// SV-7.8-AGGREGATE-ASSOC-QUEUE: Associative arrays, queues, dyn arrays, methods
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, AggregateAssocQueueDynArrayAndMethods) {
  constexpr const char* kSrc = R"sv(
module top;
  int aa_int[int];
  int aa_str[string];
  int aa_wc[*];
  int q[$];
  int q2[$];
  int da[];
  int da2[];
  int f_res[$];
  int fi_res[$];
  int u_res[$];
  int k, v, ok;
  string sk;

  initial begin
    // Associative array (int keys)
    aa_int[10] = 100;
    aa_int[3]  = 30;
    aa_int[20] = 200;
    ok = aa_int.first(k);
    $display("AAI num=%0d ex=%0d,%0d first=%0d:%0d", aa_int.num(), aa_int.exists(10),
             aa_int.exists(9), ok, k);
    ok = aa_int.next(k);
    $display("AAI_NEXT=%0d:%0d", ok, k);
    ok = aa_int.last(k);
    $display("AAI_LAST=%0d:%0d", ok, k);
    ok = aa_int.prev(k);
    $display("AAI_PREV=%0d:%0d", ok, k);
    aa_int.delete(10);
    $display("AAI_DEL=%0d,%0d", aa_int.num(), aa_int.exists(10));
    aa_int.delete();
    $display("AAI_CLR=%0d", aa_int.num());

    // Associative array (string keys + wildcard)
    aa_str["beta"] = 2;
    aa_str["alpha"] = 1;
    aa_str["gamma"] = 3;
    ok = aa_str.first(sk);
    $display("AAS_FIRST=%0d:%s=%0d", ok, sk, aa_str[sk]);
    ok = aa_str.last(sk);
    $display("AAS_LAST=%0d:%s", ok, sk);
    aa_wc[5] = 55;
    aa_wc[1] = 11;
    $display("AAWC=%0d,%0d,%0d", aa_wc.num(), aa_wc.exists(5), aa_wc[5]);

    // Queues
    q = {10, 20, 30};
    q.push_back(40);
    q.push_front(5);
    q.insert(2, 15);
    $display("Q=%0d:%0d,%0d,%0d", q.size(), q[0], q[2], q[$]);
    v = q.pop_front();
    $display("QPF=%0d", v);
    v = q.pop_back();
    $display("QPB=%0d", v);
    q2 = q[1:2];
    $display("QSL=%0d:%0d,%0d", q2.size(), q2[0], q2[1]);
    q.delete(1);
    $display("QDL=%0d:%0d", q.size(), q[1]);

    // Dynamic arrays + copy-resize + delete
    da = new[3];
    da[0] = 7; da[1] = 2; da[2] = 9;
    da2 = new[5](da);
    $display("DA=%0d,%0d:%0d,%0d,%0d", da.size(), da2.size(), da2[0], da2[2], da2[3]);

    // Array locator, reduction, ordering methods
    f_res = da.find(x) with (x > 5);
    fi_res = da.find_index(x) with (x > 5);
    $display("FIND=%0d:%0d,%0d FI=%0d:%0d,%0d SUM=%0d",
             f_res.size(), f_res[0], f_res[1], fi_res.size(), fi_res[0], fi_res[1], da.sum());
    q = {3, 1, 2, 1, 3};
    u_res = q.unique();
    q.sort();
    $display("UNIQ=%0d SORT=%0d,%0d,%0d,%0d,%0d", u_res.size(), q[0], q[1], q[2], q[3], q[4]);
    q.rsort();
    $display("RSORT=%0d,%0d,%0d,%0d,%0d", q[0], q[1], q[2], q[3], q[4]);
    q.reverse();
    $display("REV=%0d,%0d,%0d,%0d,%0d", q[0], q[1], q[2], q[3], q[4]);
    q.shuffle();
    $display("SHUF=%0d,%0d", q.size(), q.sum());
    da.delete();
    $display("DADEL=%0d", da.size());
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "wave3a_aggregates.sv");
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  Kernel k(*res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text,
            "AAI num=3 ex=1,0 first=1:3\n"
            "AAI_NEXT=1:10\n"
            "AAI_LAST=1:20\n"
            "AAI_PREV=1:10\n"
            "AAI_DEL=2,0\n"
            "AAI_CLR=0\n"
            "AAS_FIRST=1:alpha=1\n"
            "AAS_LAST=1:gamma\n"
            "AAWC=2,1,55\n"
            "Q=6:5,15,40\n"
            "QPF=5\n"
            "QPB=40\n"
            "QSL=2:15,20\n"
            "QDL=3:20\n"
            "DA=3,5:7,9,0\n"
            "FIND=2:7,9 FI=2:0,2 SUM=18\n"
            "UNIQ=3 SORT=1,1,2,3,3\n"
            "RSORT=3,3,2,1,1\n"
            "REV=1,1,2,3,3\n"
            "SHUF=5,10\n"
            "DADEL=0\n");
}

// -----------------------------------------------------------------------------
// SV-9.2.2.4-ALWAYS-FF-MULTIDRIVER-NEG: always_ff + another driver rejected
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, AlwaysFfMultiDriverRejected) {
  // 1. Two always_ff blocks driving the same variable.
  constexpr const char* kTwoFf = R"sv(
module top;
  logic clk = 0, q;
  always_ff @(posedge clk) q <= 1'b1;
  always_ff @(posedge clk) q <= 1'b0;
endmodule
)sv";
  auto r1 = CompileSv(kTwoFf, "wave3a_aff_dup.sv");
  ASSERT_FALSE(r1.Ok());
  EXPECT_NE(FormatDiags(r1).find("always_ff"), std::string::npos) << FormatDiags(r1);

  // 2. always_ff + continuous assign driving the same variable.
  constexpr const char* kFfAndAssign = R"sv(
module top;
  logic clk = 0, d = 0, q;
  always_ff @(posedge clk) q <= d;
  assign q = 1'b0;
endmodule
)sv";
  auto r2 = CompileSv(kFfAndAssign, "wave3a_aff_assign.sv");
  ASSERT_FALSE(r2.Ok());
  const std::string d2 = FormatDiags(r2);
  EXPECT_TRUE(d2.find("always_ff") != std::string::npos ||
              d2.find("cannot mix continuous and procedural") != std::string::npos)
      << d2;

  // 2b. always_ff + always_comb driving the same variable.
  constexpr const char* kFfAndComb = R"sv(
module top;
  logic clk = 0, d = 0, q;
  always_ff @(posedge clk) q <= d;
  always_comb q = 1'b0;
endmodule
)sv";
  auto r2b = CompileSv(kFfAndComb, "wave3a_aff_comb.sv");
  ASSERT_FALSE(r2b.Ok());
  EXPECT_NE(FormatDiags(r2b).find("always_ff"), std::string::npos) << FormatDiags(r2b);

  // 3. Positive: disjoint constant bit-slices driven by two always_ff blocks are legal.
  constexpr const char* kDisjointOk = R"sv(
module top;
  logic clk = 0;
  logic [1:0] q = 2'b00;
  always_ff @(posedge clk) q[0] <= 1'b1;
  always_ff @(posedge clk) q[1] <= 1'b1;
  initial begin
    #1 clk = 1'b1;
    #1 $display("DISJOINT=%b", q);
    $finish;
  end
endmodule
)sv";
  auto r3 = CompileSv(kDisjointOk, "wave3a_aff_disjoint_ok.sv");
  ASSERT_TRUE(r3.Ok()) << FormatDiags(r3);
  Kernel k(*r3.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "DISJOINT=11\n");
}

// -----------------------------------------------------------------------------
// SV-12.7.3-FOREACH-MULTIDIM-NEG: duplicate var, excess dims, non-array, write
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, ForeachMultidimInvalidFormsRejected) {
  auto r_dup = CompileSv(R"sv(
module top;
  int a[2][3];
  initial foreach (a[i, i]) $display("%0d", i);
endmodule
)sv",
                         "wave3a_foreach_dup.sv");
  ASSERT_FALSE(r_dup.Ok());
  EXPECT_NE(FormatDiags(r_dup).find("duplicate foreach"), std::string::npos) << FormatDiags(r_dup);

  auto r_excess = CompileSv(R"sv(
module top;
  int a[2][3];
  initial foreach (a[i, j, k]) $display("%0d", i);
endmodule
)sv",
                            "wave3a_foreach_excess.sv");
  ASSERT_FALSE(r_excess.Ok());
  EXPECT_NE(FormatDiags(r_excess).find("exceeding"), std::string::npos) << FormatDiags(r_excess);

  auto r_nonarr = CompileSv(R"sv(
module top;
  int scalar_x;
  initial foreach (scalar_x[i]) $display("%0d", i);
endmodule
)sv",
                            "wave3a_foreach_nonarr.sv");
  ASSERT_FALSE(r_nonarr.Ok());
  EXPECT_NE(FormatDiags(r_nonarr).find("not an array"), std::string::npos) << FormatDiags(r_nonarr);

  auto r_write = CompileSv(R"sv(
module top;
  int a[4];
  initial foreach (a[i]) i = 2;
endmodule
)sv",
                           "wave3a_foreach_write.sv");
  ASSERT_FALSE(r_write.Ok());
  EXPECT_NE(FormatDiags(r_write).find("read-only foreach"), std::string::npos)
      << FormatDiags(r_write);
}

// -----------------------------------------------------------------------------
// SV-14.12-DEFAULT-CLOCKING-NEG: duplicate default & global clocking rejected
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, DuplicateDefaultAndGlobalClockingRejected) {
  auto r_def = CompileSv(R"sv(
module top;
  logic clk = 0;
  default clocking cb1 @(posedge clk); endclocking
  default clocking cb2 @(posedge clk); endclocking
endmodule
)sv",
                         "wave3a_dup_default_cb.sv");
  ASSERT_FALSE(r_def.Ok());
  EXPECT_NE(FormatDiags(r_def).find("duplicate 'default clocking'"), std::string::npos)
      << FormatDiags(r_def);

  auto r_glob = CompileSv(R"sv(
module top;
  logic clk = 0;
  global clocking gc1 @(posedge clk); endclocking
  global clocking gc2 @(posedge clk); endclocking
endmodule
)sv",
                          "wave3a_dup_global_cb.sv");
  ASSERT_FALSE(r_glob.Ok());
  EXPECT_NE(FormatDiags(r_glob).find("duplicate 'global clocking'"), std::string::npos)
      << FormatDiags(r_glob);
}

// -----------------------------------------------------------------------------
// SV-20-UTILITY-SYSTASKS: IEEE 1800-2023 §20 golden-value verification
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, UtilitySystasksGoldenValues) {
  constexpr const char* kSrc = R"sv(
`timescale 1ns/1ps
module top;
  logic [7:0] v8;
  logic [3:0] arr [2:5];
  int a2d [0:2][1:4];
  int da[];
  int pv;
  initial begin
    v8 = 8'b1011_0100;
    da = new[5];
    $display("BIT clog2=%0d bits=%0d ones=%0d cbits=%0d cbitsx=%0d oh=%0d oh0=%0d unk=%0d",
      $clog2(17), $bits(v8), $countones(v8), $countbits(v8, 1'b1, 1'b0),
      $countbits(4'b10xz, 1'bx, 1'bz), $onehot(8'b0001_0000), $onehot0(8'b0000_0000),
      $isunknown(8'b10x0_0000));
    $display("DIM sz=%0d l=%0d r=%0d lo=%0d hi=%0d inc=%0d d=%0d ud=%0d sz2=%0d dasz=%0d dar=%0d",
      $size(arr), $left(arr), $right(arr), $low(arr), $high(arr), $increment(arr),
      $dimensions(a2d), $unpacked_dimensions(a2d), $size(a2d, 2), $size(da), $right(da));
    $display("SIGN s=%0d u=%0d itor=%.1f rtoi=%0d rb=%0h btr=%.2f srb=%0h btsr=%.2f",
      $signed(4'hf), $unsigned(-4'sd1), $itor(7), $rtoi(7.9),
      $realtobits(1.5), $bitstoreal($realtobits(1.5)),
      $shortrealtobits(2.25), $bitstoshortreal($shortrealtobits(2.25)));
    $display("MATH ln=%.3f log10=%.3f exp=%.3f sqrt=%.3f pow=%.3f fl=%.1f cl=%.1f",
      $ln(2.718281828), $log10(1000.0), $exp(1.0), $sqrt(16.0), $pow(2.0, 3.0), $floor(2.7),
      $ceil(2.3));
    $display("TRIG sin=%.3f cos=%.3f tan=%.3f hyp=%.3f atan2=%.3f",
      $sin(0.0), $cos(0.0), $tan(0.0), $hypot(3.0, 4.0), $atan2(1.0, 1.0));
    #5;
    $display("TIME t=%0t st=%0d rt=%.2f PLUS=%0d,%0d,%0d",
      $time, $stime, $realtime, $test$plusargs("FOO"), $value$plusargs("BAR=%d", pv), pv);
    $info("SEV_INFO");
    $warning("SEV_WARN");
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "wave3a_systasks.sv");
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  RunOptions ropts;
  ropts.plusargs = {"FOO", "BAR=123"};
  Kernel k(*res.design, ropts);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_NE(run->stdout_text.find("BIT clog2=5 bits=8 ones=4 cbits=8 cbitsx=2 oh=1 oh0=1 unk=1"),
            std::string::npos)
      << run->stdout_text;
  EXPECT_NE(run->stdout_text.find("DIM sz=4 l=2 r=5 lo=2 hi=5 inc=-1 d=3 ud=2 sz2=4 dasz=5 dar=4"),
            std::string::npos)
      << run->stdout_text;
  EXPECT_NE(
      run->stdout_text.find(
          "SIGN s=-1 u=15 itor=7.0 rtoi=7 rb=3ff8000000000000 btr=1.50 srb=40100000 btsr=2.25"),
      std::string::npos)
      << run->stdout_text;
  EXPECT_NE(run->stdout_text.find(
                "MATH ln=1.000 log10=3.000 exp=2.718 sqrt=4.000 pow=8.000 fl=2.0 cl=3.0"),
            std::string::npos)
      << run->stdout_text;
  EXPECT_NE(run->stdout_text.find("TRIG sin=0.000 cos=1.000 tan=0.000 hyp=5.000 atan2=0.785"),
            std::string::npos)
      << run->stdout_text;
  EXPECT_NE(run->stdout_text.find("TIME t=5 st=5 rt=5.00 PLUS=1,1,123"), std::string::npos)
      << run->stdout_text;
  EXPECT_NE(run->stdout_text.find("SEV_INFO"), std::string::npos);
  EXPECT_NE(run->stdout_text.find("SEV_WARN"), std::string::npos);
}

// -----------------------------------------------------------------------------
// SV-34-PROTECT-ENVELOPE: IEEE 1800-2023 §34 `pragma protect envelopes
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, PragmaProtectEnvelope) {
  constexpr const char* kSrc = R"sv(
`pragma protect begin_protected
`pragma protect version = 1
`pragma protect encrypt_agent = "svpp_test"
`pragma protect key_keyowner = "Example"
`pragma protect key_method = "rsa"
`pragma protect encoding = (enctype = "base64", line_length = 64, bytes = 12)
`pragma protect key_block
QUFBQUJCQkJDQ0ND
`pragma protect data_method = "aes128-cbc"
`pragma protect data_block
REREREVFRUVGRkZG
`pragma protect end_protected

module top;
  int v;
  initial begin
    v = 123;
    $display("PROTECT_OK v=%0d", v);
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "wave3a_protect.sv");
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  Kernel k(*res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "PROTECT_OK v=123\n");
}

// -----------------------------------------------------------------------------
// UVM-8-CALLBACKS-VISITORS (`M4 area=7, mode=1`): uvm_callbacks + uvm_visitor
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, Uvm12CallbacksAndVisitors) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
package wave3a_cb_vis_pkg;
  import uvm_pkg::*;

  class drv_cb extends uvm_callback;
    int pre_hits = 0;
    function new(string name = "drv_cb");
      super.new(name);
    endfunction
    virtual function void pre_drive(ref int val);
      pre_hits++;
      val = val + 10;
    endfunction
  endclass

  class cb_driver extends uvm_component;
    `uvm_component_utils(cb_driver)
    `uvm_register_cb(cb_driver, drv_cb)
    int driven_sum = 0;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    function void drive(int v);
      `uvm_do_callbacks(cb_driver, drv_cb, pre_drive(v))
      driven_sum += v;
    endfunction
  endclass

  class tree_visitor extends uvm_visitor#(uvm_component);
    `uvm_object_utils(tree_visitor)
    int visited = 0;
    int began = 0;
    int ended = 0;
    string order_csv = "";
    function new(string name = "tree_visitor");
      super.new(name);
    endfunction
    virtual function void begin_v(); began++; endfunction
    virtual function void end_v(); ended++; endfunction
    virtual function void visit(uvm_component node);
      visited++;
      if (order_csv != "") order_csv = {order_csv, ","};
      order_csv = {order_csv, node.get_name()};
    endfunction
  endclass

  class cb_vis_test extends uvm_test;
    `uvm_component_utils(cb_vis_test)
    cb_driver drv_a, drv_b;
    drv_cb cb1, cb2;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      drv_a = cb_driver::type_id::create("drv_a", this);
      drv_b = cb_driver::type_id::create("drv_b", this);
      cb1 = new("cb1");
      cb2 = new("cb2");
    endfunction
    virtual task run_phase(uvm_phase phase);
      uvm_top_down_visitor_adapter#(uvm_component) td = new("td");
      uvm_bottom_up_visitor_adapter#(uvm_component) bu = new("bu");
      uvm_component_proxy proxy = new("proxy");
      tree_visitor v_td = new("v_td");
      tree_visitor v_bu = new("v_bu");
      phase.raise_objection(this);
      uvm_callbacks#(cb_driver, drv_cb)::add(drv_a, cb1);
      uvm_callbacks#(cb_driver, drv_cb)::add(drv_a, cb2);
      drv_a.drive(5);   // 5 + 10 + 10 = 25
      uvm_callbacks#(cb_driver, drv_cb)::delete(drv_a, cb2);
      drv_a.drive(5);   // 5 + 10 = 15 => sum = 40
      td.accept(this, v_td, proxy);
      bu.accept(this, v_bu, proxy);
      $display("UVM_CB_VIS sum=%0d cb1=%0d cb2=%0d td=%0d:%s bu=%0d:%s be=%0d,%0d",
               drv_a.driven_sum, cb1.pre_hits, cb2.pre_hits,
               v_td.visited, v_td.order_csv, v_bu.visited, v_bu.order_csv,
               v_td.began, v_td.ended);
      phase.drop_objection(this);
    endtask
  endclass
endpackage

module top;
  import uvm_pkg::*;
  import wave3a_cb_vis_pkg::*;
  initial run_test("cb_vis_test");
endmodule
)sv";

  auto res = CompileWithUvm(kSrc, "wave3a_uvm_cb_vis.sv");
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  RunOptions ropts;
  ropts.plusargs = {"UVM_NO_RELNOTES"};
  Kernel k(*res.design, ropts);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_NE(run->stdout_text.find("UVM_CB_VIS sum=40 cb1=2 cb2=1 td=3:uvm_test_top,drv_a,drv_b "
                                  "bu=3:drv_a,drv_b,uvm_test_top be=1,1"),
            std::string::npos)
      << run->stdout_text;
  EXPECT_NE(run->stdout_text.find("UVM_ERROR :    0"), std::string::npos) << run->stdout_text;
}

// -----------------------------------------------------------------------------
// AMS1666_1-10: Accellera UVM-MS SV/Verilog-AMS upward OOMR + real proxy bridge
// -----------------------------------------------------------------------------
TEST(SvppWave3aTest, UvmMsBridgeUpwardOomrAndRealProxy) {
  constexpr const char* kSrc = R"sv(
module analog_core(input real vin, output real vout);
  `include "uvm_ms_includes.vamsh"
  assign vout = vin * 2.0;
  initial begin
    #1;
    `uvm_ms_info("CORE", "upward_oomr_from_analog_core", UVM_LOW)
    `uvm_ms_warning("CORE_W", "upward_warn_from_core")
  end
endmodule

module ms_bridge;
  import uvm_pkg::*;
  import uvm_ms_pkg::*;
  `include "uvm_ms_includes.svh"

  real vin_sig, vout_sig;
  analog_core u_core(.vin(vin_sig), .vout(vout_sig));

  class adc_proxy extends uvm_ms_proxy;
    real last_v;
    function new(string name = "adc_proxy");
      super.new(name);
      this.last_v = 0.0;
    endfunction
    virtual function void drive_v(input real v);
      this.last_v = v;
      vin_sig = v;
    endfunction
    virtual function real read_v();
      return vout_sig;
    endfunction
  endclass

  adc_proxy p;
  initial begin
    p = new("p");
    p.drive_v(1.75);
    #2;
    $display("UVM_MS_BRIDGE last_v=%.3f vout=%.3f rtoi=%0d", p.last_v, p.read_v(), $rtoi(p.read_v()));
    $finish;
  end
endmodule
)sv";

  auto res = CompileWithUvm(kSrc, "wave3a_uvm_ms.sv", /*with_uvm_ms=*/true);
  ASSERT_TRUE(res.Ok()) << FormatDiags(res);
  RunOptions ropts;
  ropts.plusargs = {"UVM_NO_RELNOTES"};
  Kernel k(*res.design, ropts);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_NE(run->stdout_text.find("[CORE] upward_oomr_from_analog_core"), std::string::npos)
      << run->stdout_text;
  EXPECT_NE(run->stdout_text.find("[CORE_W] upward_warn_from_core"), std::string::npos)
      << run->stdout_text;
  EXPECT_NE(run->stdout_text.find("UVM_MS_BRIDGE last_v=1.750 vout=3.500 rtoi=3"),
            std::string::npos)
      << run->stdout_text;
}

}  // namespace
