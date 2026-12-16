// Copyright (c) 2026 Mayur Kubavat. All rights reserved.
// IEEE 1800-2023 SystemVerilog Gotchas & Compliance Testsuite.
// Covers classic Sutherland/Mills + DV/OpenTitan edge cases across literals, preprocessor,
// width/signedness, short-circuiting, 4-state X/Z semantics, containers, OOP, events,
// strict elaboration diagnostics (E3011/E3012), and unmodified Accellera UVM 1.2 CLI contracts.

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

#include "svpp/base/diagnostic.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::frontend::CompileResult;
using svpp::ir::SimDesign;
using svpp::sim::Kernel;

CompileResult CompileSv(std::string_view src, std::string_view filename) {
  svpp::frontend::CompileOptions opts;
  return svpp::frontend::CompileStringWithDiagnostics(std::string(filename), std::string(src),
                                                      opts);
}

std::string FormatErrors(const CompileResult& res) {
  std::ostringstream oss;
  for (const auto& d : res.diagnostics.Diagnostics()) {
    oss << "[" << svpp::DiagnosticCodeId(d.code) << "] " << d.message << " (L" << d.span.line
        << ")";
    for (const auto& sug : d.suggestions) {
      oss << " hint:" << sug;
    }
    oss << "\n";
  }
  return oss.str();
}

uint64_t ReadU64(const SimDesign& design, const Kernel& kernel, std::string_view hier) {
  auto id = design.FindSignal(hier);
  EXPECT_TRUE(id.has_value()) << "Missing signal: " << hier;
  if (!id.has_value()) {
    return 0xBAD0'0000u;
  }
  auto v = kernel.State().ReadEffective(*id);
  EXPECT_TRUE(v.has_value()) << "Failed to read signal: " << hier;
  return v.has_value() ? v->ToU64().value_or(0xDEAD'BEEFu) : 0xBAD0'0001u;
}

std::string ReadLogicStr(const SimDesign& design, const Kernel& kernel, std::string_view hier) {
  auto id = design.FindSignal(hier);
  EXPECT_TRUE(id.has_value()) << "Missing signal: " << hier;
  if (!id.has_value()) {
    return "<missing>";
  }
  auto v = kernel.State().ReadEffective(*id);
  return v.has_value() ? v->FormatCompactSv() : "<err>";
}

struct CliRunResult {
  int exit_code = -1;
  std::string output;
};

CliRunResult RunSvppCli(const std::string& args) {
  const std::string cmd = std::string("\"") + SVPP_CLI_BIN_PATH + "\" " + args + " 2>&1";
  FILE* pipe = popen(cmd.c_str(), "r");
  if (pipe == nullptr) {
    return CliRunResult{.exit_code = -1, .output = "popen failed"};
  }
  std::string out;
  std::array<char, 4096> buf{};
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
    out += buf.data();
  }
  const int raw_status = pclose(pipe);
#if !defined(_WIN32)
  const int code = WIFEXITED(raw_status) ? WEXITSTATUS(raw_status) : raw_status;
#else
  const int code = raw_status;
#endif
  return CliRunResult{.exit_code = code, .output = std::move(out)};
}

void ExpectOutputOnBothBackends(std::string_view source, std::string_view filename,
                                std::string_view expected) {
  auto res = CompileSv(source, filename);
  ASSERT_FALSE(res.diagnostics.HasErrors()) << FormatErrors(res);
  ASSERT_TRUE(res.design.has_value());
  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    svpp::sim::RunOptions opts;
    opts.backend = backend;
    opts.threads = 4;
    Kernel kernel(*res.design, opts);
    auto run = kernel.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text, expected);
  }
}

TEST(SvppIeeeGotchasTest, StaticStreamInitializesOnceBeforeInitialBlocks) {
  ExpectOutputOnBothBackends(
      R"sv(
module top;
  int a = 1;
  int b = 2;
  int c = 3;
  initial begin
    a = 9;
    repeat (2) begin
      static bit [95:0] exact = {<<32{a, b, c}};
      static bit [127:0] padded = {<<32{a, b, c}};
      $display("%d %h", exact, padded);
      a = 11;
    end
  end
endmodule
)sv",
      "static_stream.sv",
      "55340232229718589441 00000003000000020000000100000000\n"
      "55340232229718589441 00000003000000020000000100000000\n");
}

TEST(SvppIeeeGotchasTest, WideDecimalPreservesSignAndFourState) {
  ExpectOutputOnBothBackends(
      R"sv(
module top;
  bit signed [64:0] smallest;
  bit [127:0] largest;
  initial begin
    smallest = 65'h1_00000000_00000000;
    largest = '1;
    $display("%0d %d %0d %0d %0d", smallest, largest, 72'd0, 72'bx, 72'bz);
  end
endmodule
)sv",
      "wide_display.sv", "-18446744073709551616 340282366920938463463374607431768211455 0 x z\n");
}

TEST(SvppIeeeGotchasTest, TaggedUnionPrintsOnlyActiveMember) {
  ExpectOutputOnBothBackends(
      R"sv(
module top;
  typedef union tagged {
    void Empty;
    bit [3:0] valid;
    int Data;
  } value_t;
  value_t value;
  initial begin
    value_t local_value;
    value = tagged valid (10);
    $display("%p", value);
    local_value = tagged Data (-17);
    $display("%s", $sformatf("%p", local_value));
    value = tagged Empty;
    $display("%p", value);
  end
endmodule
)sv",
      "tagged_print.sv", "'{valid:10}\n'{Data:-17}\n'{Empty}\n");
}

TEST(SvppIeeeGotchasTest, TaggedUnionChecksOnlyEvaluatedMemberReads) {
  ExpectOutputOnBothBackends(
      R"sv(
module top;
  typedef union tagged {
    void Empty;
    bit Flag;
    int Data;
  } value_t;
  value_t value;
  initial begin
    value = tagged Empty;
    if (value matches tagged Data)
      $display("unexpected %0d", value.Data);
    $display("skipped=%0d", 1 ? 4 : value.Data);
    value = tagged Flag (1);
    $display("flag=%0d", value.Flag);
    value = tagged Data (17);
    $display("data=%0d", value.Data);
  end
endmodule
)sv",
      "active_member.sv", "skipped=4\nflag=1\ndata=17\n");
}

TEST(SvppIeeeGotchasTest, InactiveTaggedUnionReadsFailAtRuntime) {
  // Cover ordinary, single-bit, nested and indexed reads, plus a continuous driver.
  auto check = [](const char* source, const char* member) {
    SCOPED_TRACE(source);
    auto res = CompileSv(source, "inactive_member.sv");
    ASSERT_FALSE(res.diagnostics.HasErrors()) << FormatErrors(res);
    ASSERT_TRUE(res.design.has_value());
    for (auto backend :
         {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
      svpp::sim::RunOptions opts;
      opts.backend = backend;
      opts.threads = 4;
      Kernel kernel(*res.design, opts);
      auto run = kernel.Run();
      ASSERT_FALSE(run.has_value());
      EXPECT_EQ(run.error().code, svpp::ErrorCode::kRuntime);
      EXPECT_GT(run.error().loc.line, 0u);
      EXPECT_NE(
          run.error().message.find(std::string("inactive tagged union member '") + member + "'"),
          std::string::npos)
          << run.error().Format();
    }
  };
  check(R"sv(
module top;
  typedef union tagged { void Empty; int Data; } value_t;
  value_t value;
  int result;
  initial begin
    value = tagged Empty;
    result = value.Data;
  end
endmodule
)sv",
        "Data");
  check(R"sv(
module top;
  typedef union tagged { void Empty; bit Flag; int Data; } value_t;
  value_t value;
  initial begin
    value = tagged Flag (1);
    value = tagged Data (2);
    $display("%0d", value.Flag);
  end
endmodule
)sv",
        "Flag");
  check(R"sv(
module top;
  typedef union tagged { void Empty; struct packed { int data; } Defined; } value_t;
  value_t value;
  initial begin
    value = tagged Empty;
    $display("%0d", value.Defined.data);
  end
endmodule
)sv",
        "Defined");
  check(R"sv(
module top;
  typedef union tagged { void Empty; logic [1:0][7:0] Data; } value_t;
  value_t value;
  initial begin
    value = tagged Empty;
    $display("%0d", value.Data[1]);
  end
endmodule
)sv",
        "Data");
  check(R"sv(
module top;
  typedef union tagged { void Empty; bit Flag; int Data; } value_t;
  value_t value;
  bit enable;
  wire flag;
  assign flag = enable && value.Flag;
  initial begin
    value = tagged Empty;
    #1 enable = 1;
    #1;
  end
endmodule
)sv",
        "Flag");
}

TEST(SvppIeeeGotchasTest, PackedLiteralConcatenationFeedsStreamingAndStringConsumers) {
  auto res = CompileSv(R"sv(
module top;
  int a = {"A", "B", "C", "D"};
  int reversed;
  bit [79:0] wide;
  bit [31:0] mixed, repeat_pair;
  string text;
  initial begin
    reversed = {<< byte {a}};
    $display("bytes=%h,%h,%h", a, reversed, {<<8{32'h41424344}});
    wide = {"123456789", "0"};
    mixed = {"A",8'h42,"CD"};
    repeat_pair = {2{"XY"}};
    text = {"AB","CD"};
    $display("mixed=%0s,%0s,%0d,%0d", {"A",8'h42,"C"}, {2{"A",8'h42}},
             {"A",8'h42} == "AB", {"A",8'h42} == "A66");
    $display("packed=%h,%h,%h text=%s", wide, mixed, repeat_pair, text);
  end
endmodule
)sv",
                       "packed_literal_stream.sv");
  ASSERT_FALSE(res.diagnostics.HasErrors()) << FormatErrors(res);
  ASSERT_TRUE(res.design.has_value());
  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    svpp::sim::RunOptions opts;
    opts.backend = backend;
    opts.threads = 4;
    Kernel kernel(*res.design, opts);
    auto run = kernel.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text,
              "bytes=41424344,44434241,44434241\n"
              "mixed=ABC,ABAB,1,0\n"
              "packed=31323334353637383930,41424344,58595859 text=ABCD\n");
  }
}

TEST(SvppIeeeGotchasTest, AssignmentExpressionStoresAndReturnsConvertedValue) {
  auto res = CompileSv(R"sv(
module top;
  int a, b, c;
  logic [7:0] stream;
  bit [3:0] nib;
  logic signed [3:0] sn;
  function automatic int bump(input int x);
    int y;
    y = (x += 2);
    return x + y;
  endfunction
  function automatic int split(input int y);
    bit [3:0] m,n;
    int z;
    z = ({m,n} = y + 3);
    return z + m + n;
  endfunction
  wire [7:0] from_bump, from_split;
  assign from_bump = bump(c);
  assign from_split = split(c);
  initial begin
    a = (b = (c = 5));
    $display("chain %0d %0d %0d", a,b,c);
    a = (b += (c -= 3) + 1);
    $display("compound %0d %0d %0d", a,b,c);
    a = (nib = 8'hf3);
    b = (sn = 4'hf);
    $display("width %0d %0d %0d %0d", a,nib,b,sn);
    a = (nib = 4'bx1z0);
    $display("two-state %0d %0d", a,nib);
    a = 0 && (b = 10);
    c = 1 ? (nib += 1) : (b = 11);
    $display("lazy %0d %0d %0d %0d", a,b,c,nib);
    $display("automatic %0d", bump(4));
    a = (stream = {>>{4'hf}});
    $display("stream %0d %0d", a,stream);
    c = 14;
    #1;
    $display("driver %0d %0d",from_bump,from_split);
  end
endmodule
)sv",
                       "assignment_expr.sv");
  ASSERT_FALSE(res.diagnostics.HasErrors()) << FormatErrors(res);
  ASSERT_TRUE(res.design.has_value());
  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    svpp::sim::RunOptions opts;
    opts.backend = backend;
    opts.threads = 4;
    Kernel kernel(*res.design, opts);
    auto run = kernel.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(run->stdout_text,
              "chain 5 5 5\ncompound 8 8 2\nwidth 3 3 -1 -1\n"
              "two-state 4 4\nlazy 0 -1 5 5\nautomatic 12\nstream 240 240\ndriver 32 19\n");
  }
}

TEST(SvppIeeeGotchasTest, AssignmentExpressionUsesDeclaredPackedBounds) {
  auto res = CompileSv(R"sv(
module top;
  logic [9:2] down;
  logic [0:7] up;
  int x,y;
  initial begin
    down = 0;
    up = 0;
    x = (down[2] = 1);
    y = (up[0] = 1);
    $display("index %0d %0d %0d %0d", x,y,down,up);
    x = (down[9:6] = 4'ha);
    y = (up[4:7] = 4'h3);
    $display("slice %0d %0d %0d %0d", x,y,down,up);
    x = (down[2 +: 4] = 4'hf);
    y = (up[3 -: 4] = 4'hf);
    $display("part %0d %0d %0d %0d", x,y,down,up);
  end
endmodule
)sv",
                       "assignment_bounds.sv");
  ASSERT_FALSE(res.diagnostics.HasErrors()) << FormatErrors(res);
  ASSERT_TRUE(res.design.has_value());
  Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "index 1 1 1 128\nslice 10 3 161 131\npart 15 15 175 243\n");
}

TEST(SvppIeeeGotchasTest, AssignmentExpressionRequiresProceduralContext) {
  for (const auto* source : {"module top; int a,b; assign a = (b = 2); endmodule",
                             "module top; int a,b; initial force a = (b = 2); endmodule",
                             "module top; int a,b; initial force a[(b = 2)] = 1; endmodule",
                             "module top; int a,b; initial @(posedge (b = 2)) a = 3; endmodule"}) {
    auto res = CompileSv(source, "invalid_assignment_expr.sv");
    EXPECT_FALSE(res.Ok()) << source;
  }
}

// 1. IEEE 1800-2023 §5.7.1, §5.8, §5.9, §22.5.1: Literals, fill vs based, macro splice, time scale.
TEST(SvppIeeeGotchasTest, LiteralsPreprocessorAndTimeScaling) {
  constexpr const char* kSrc = R"sv(
`timescale 1ns/1ps
`define BOOT_ADDR 0000_0080
`define LOW_MASK  0F

module top;
  logic [14:0] w15_zero;
  logic [14:0] w15_ones;
  logic [15:0] fill_ones;
  logic [15:0] based_one;
  logic [31:0] spliced_addr;
  logic [15:0] spliced_mask;
  time         t_ns;
  time         t_us;
  time         t_big;
  int          str_eq_ok;
  int          all_ok;

  initial begin
    w15_zero = 15'h0;
    w15_ones = 15'h7fff;
    fill_ones = '1;
    based_one = 'b1;
    spliced_addr = 32'h`BOOT_ADDR;
    spliced_mask = 16'h00`LOW_MASK;
    t_ns = 10ns;
    t_us = 2us;
    t_big = 5s;

    begin
      automatic string s = "+UVM_TESTNAME=foo";
      str_eq_ok = (s[0] == "+" && s.getc(0) == 8'h2b && s.substr(1, 3) == "UVM") ? 1 : 0;
    end

    all_ok = (w15_zero === 15'h0 &&
              w15_ones === 15'h7fff &&
              fill_ones === 16'hffff &&
              based_one === 16'h0001 &&
              spliced_addr === 32'h0000_0080 &&
              spliced_mask === 16'h000f &&
              t_ns == 10 &&
              t_us == 2000 &&
              t_big == 64'd5_000_000_000 &&
              str_eq_ok == 1) ? 1 : 0;
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "gotchas_literals.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.w15_zero"), 0u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.w15_ones"), 0x7fffu);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.fill_ones"), 0xffffu);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.based_one"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.spliced_addr"), 0x80u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.spliced_mask"), 0x0fu);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.t_ns"), 10u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.t_us"), 2000u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.t_big"), 5'000'000'000ull);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.str_eq_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.all_ok"), 1u);
}

// 2. IEEE 1800-2023 §11.4.2, §11.4.7, §11.5.1, §11.6, §11.8: Width, signedness, short-circuit, ++.
TEST(SvppIeeeGotchasTest, WidthSignednessShortCircuitAndIncDec) {
  constexpr const char* kSrc = R"sv(
class box;
  int idx;
  int q[$];
  function new();
    idx = -1;
    q.push_back(10);
    q.push_back(20);
  endfunction
  function int cmp_neg_vs_size();
    return (idx >= q.size()) ? 1 : 0;
  endfunction
endclass

module top;
  logic [4:0]       ctx_sum;
  logic [4:0]       self_sum;
  logic signed [7:0] neg_byte;
  int               partsel_unsigned;
  int               mixed_cmp_unsigned;
  int               signed_cmp;
  int               side_effects;
  int               sc_and_ok;
  int               sc_or_ok;
  int               sc_imp_ok;
  int               incdec_ok;
  int               class_signed_ok;

  function automatic int bump();
    side_effects = side_effects + 1;
    return 1;
  endfunction

  initial begin
    automatic logic [3:0] a = 4'hF;
    automatic logic [3:0] b = 4'h1;
    automatic int x = 5;
    int r1, r2, r3, r4;
    box bx;

    // Context-determined vs self-determined addition (§11.6)
    ctx_sum = a + b;
    self_sum = {1'b0, (a + b)};  // concat operand is self-determined 4-bit -> wraps to 0!

    // Part-select of signed vector is always unsigned (§11.5.1)
    neg_byte = -8'sd1;
    partsel_unsigned = neg_byte[3:0];

    // Mixed signed/unsigned comparison promotes to unsigned (§11.8.1)
    mixed_cmp_unsigned = (-1 < 32'd1) ? 1 : 0;
    signed_cmp = (-1 < 1) ? 1 : 0;

    // Short-circuit &&, ||, -> (§11.4.7) must NOT evaluate RHS when LHS decides
    side_effects = 0;
    sc_and_ok = (!(0 && bump()) && side_effects == 0) ? 1 : 0;
    sc_or_ok  = ((1 || bump()) && side_effects == 0) ? 1 : 0;
    sc_imp_ok = ((0 -> bump()) && side_effects == 0) ? 1 : 0;

    // Expression-level x++, ++x, x--, --x (§11.4.2)
    r1 = x++;   // r1=5, x=6
    r2 = ++x;   // r2=7, x=7
    r3 = x--;   // r3=7, x=6
    r4 = --x;   // r4=5, x=5
    incdec_ok = (r1 == 5 && r2 == 7 && r3 == 7 && r4 == 5 && x == 5) ? 1 : 0;

    // Runtime signedness of class field vs container `.size()`
    bx = new();
    class_signed_ok = (bx.cmp_neg_vs_size() == 0 && (bx.idx < bx.q.size())) ? 1 : 0;
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "gotchas_width_signed.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.ctx_sum"), 16u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.self_sum"), 0u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.partsel_unsigned"), 15u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.mixed_cmp_unsigned"), 0u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.signed_cmp"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.sc_and_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.sc_or_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.sc_imp_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.incdec_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.class_signed_ok"), 1u);
}

// 3. IEEE 1800-2023 §11.4.5, §11.4.6, §11.4.11, §12.5: 4-state X/Z, == vs === vs ==?, case,
// ternary.
TEST(SvppIeeeGotchasTest, FourStateUnknownCaseAndTernary) {
  constexpr const char* kSrc = R"sv(
module top;
  logic       eq_x;
  logic       ceq_x;
  logic       weq_x;
  logic [3:0] tern_x;
  int         if_x_falsy;
  int         casez_hit;
  int         str_case_hit;

  initial begin
    automatic logic [3:0] v = 4'b10x1;
    automatic string      mode = "W1C";

    eq_x  = (v == 4'b10x1);
    ceq_x = (v === 4'b10x1);
    weq_x = (4'b1011 ==? 4'b10x1);
    tern_x = (1'bx) ? 4'b1010 : 4'b1100;  // IEEE §11.4.11 bit-by-bit merge -> 4'b1xx0

    if_x_falsy = 1;
    if (v == 4'b10x1) begin
      if_x_falsy = 0;  // must NOT execute when condition is 1'bx
    end

    casez (4'b1010)
      4'b10??: casez_hit = 1;
      default: casez_hit = 0;
    endcase

    case (mode)
      "RO":    str_case_hit = 1;
      "W1C":   str_case_hit = 2;
      default: str_case_hit = 0;
    endcase
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "gotchas_4state.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadLogicStr(*res.design, kernel, "top.eq_x"), "1'bx");
  EXPECT_EQ(ReadLogicStr(*res.design, kernel, "top.ceq_x"), "1'b1");
  EXPECT_EQ(ReadLogicStr(*res.design, kernel, "top.weq_x"), "1'b1");
  EXPECT_EQ(ReadLogicStr(*res.design, kernel, "top.tern_x"), "4'b1xx0");
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.if_x_falsy"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.casez_hit"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.str_case_hit"), 2u);
}

// 4. IEEE 1800-2023 §7.5/§7.8/§7.10, §8.9/§8.13/§8.14, §9.3.2/§9.7, §12.7.3, §15.5:
//    Container value semantics, OOP inheritance/statics/enums, fork-join_none capture, dynamic
//    events.
TEST(SvppIeeeGotchasTest, ContainersOopProcessesAndEvents) {
  constexpr const char* kSrc = R"sv(
typedef enum { SEV_INFO = 0, SEV_WARN = 1, SEV_ERR = 2 } sev_e;

class base_c;
  typedef enum { ACT_NONE = 0, ACT_THROW = 1, ACT_CAUGHT = 2 } act_e;
  static int shared_cnt;
  static int shadowed_cnt;
  event done_ev;
endclass

class derived_c extends base_c;
  static int shadowed_cnt;
  function int get_act_sum();
    return ACT_THROW + ACT_CAUGHT;
  endfunction
endclass

module top;
  int value_copy_ok;
  int cross_container_ok;
  int foreach_enum_ok;
  int fork_sum;
  int fork_auto_ok;
  int oop_static_enum_ok;
  int dyn_event_proc_ok;

  initial begin
    // Container deep-copy value semantics (§7.8, §7.10)
    int aa1[string];
    int aa2[string];
    int q1[$];
    int q2[$];
    int da[];
    int da2[];
    int q_cat[$];
    int sev_counts[sev_e];
    string sev_names;
    base_c b;
    derived_c d;
    process p;

    aa1["a"] = 10;
    aa1["b"] = 20;
    aa2 = aa1;
    aa1.delete();
    q1.push_back(1);
    q1.push_back(2);
    q2 = q1;
    q1.delete();
    value_copy_ok = (aa1.num() == 0 && aa2.num() == 2 && aa2["b"] == 20 &&
                     q1.size() == 0 && q2.size() == 2 && q2[1] == 2) ? 1 : 0;

    // Cross-container assignment (q = da, da = q), new[N](src), queue concat + slice
    da = q2;
    da2 = new[3](da);
    da2[2] = 3;
    q1 = da2;
    q_cat = {q1[0:1], q1[2:2]};
    cross_container_ok = (da.size() == 2 && da2.size() == 3 && da2[0] == 1 && da2[2] == 3 &&
                          q_cat.size() == 3 && q_cat[0] == 1 && q_cat[2] == 3) ? 1 : 0;

    // Enum-keyed associative array foreach (§12.7.3)
    sev_counts[SEV_INFO] = 4;
    sev_counts[SEV_ERR] = 2;
    sev_names = "";
    foreach (sev_counts[k]) begin
      sev_names = {sev_names, k.name(), ","};
    end
    foreach_enum_ok = (sev_names == "SEV_INFO,SEV_ERR,") ? 1 : 0;

    // fork...join_none with automatic loop capture (§9.3.2)
    fork_sum = 0;
    for (int i = 1; i <= 4; i++) begin
      fork
        automatic int k = i;
        begin
          #k;
          fork_sum = fork_sum + k;
        end
      join_none
    end
    wait fork;
    fork_auto_ok = (fork_sum == 10) ? 1 : 0;

    // Base static shared, derived static shadowed, obj.static_prop (§8.9), inherited enum (§8.13)
    b = new();
    d = new();
    base_c::shared_cnt = 10;
    d.shared_cnt = 42;
    base_c::shadowed_cnt = 1;
    derived_c::shadowed_cnt = 99;
    oop_static_enum_ok = (base_c::shared_cnt == 42 && b.shared_cnt == 42 &&
                          base_c::shadowed_cnt == 1 && derived_c::shadowed_cnt == 99 &&
                          d.get_act_sum() == 3) ? 1 : 0;

    // Dynamic class event field (§15.5) + paren-less process::status (§9.7)
    dyn_event_proc_ok = 0;
    p = process::self();
    fork
      begin
        @(b.done_ev);
        if (p.status == process::WAITING || p.status == process::RUNNING) begin
          dyn_event_proc_ok = 1;
        end
      end
      begin
        #2;
        -> b.done_ev;
      end
    join
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "gotchas_oop_containers.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.value_copy_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.cross_container_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.foreach_enum_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.fork_auto_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.oop_static_enum_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.dyn_event_proc_ok"), 1u);
}

// 5. Strict IEEE 1800-2023 §23.3.2 / §23.10 elaboration checks: E3011 (port) & E3012 (param).
TEST(SvppIeeeGotchasTest, StrictElaborationPortAndParamDiagnostics) {
  constexpr const char* kBadPort = R"sv(
module leaf(input logic clk_i, output logic q_o);
  assign q_o = clk_i;
endmodule
module top;
  logic a, b;
  leaf u_leaf(.clk_i(a), .q_out(b));
endmodule
)sv";
  auto port_res = CompileSv(kBadPort, "bad_port.sv");
  EXPECT_FALSE(port_res.Ok());
  EXPECT_NE(FormatErrors(port_res).find("E3011"), std::string::npos) << FormatErrors(port_res);

  constexpr const char* kPosOverflow = R"sv(
module leaf(input logic a, output logic b);
  assign b = a;
endmodule
module top;
  logic x, y, z;
  leaf u_leaf(x, y, z);
endmodule
)sv";
  auto pos_res = CompileSv(kPosOverflow, "pos_overflow.sv");
  EXPECT_FALSE(pos_res.Ok());
  EXPECT_NE(FormatErrors(pos_res).find("E3011"), std::string::npos) << FormatErrors(pos_res);

  constexpr const char* kBadParam = R"sv(
module leaf #(parameter int WIDTH = 8)(input logic [WIDTH-1:0] d);
endmodule
module top;
  logic [7:0] d;
  leaf #(.WIDHT(16)) u_leaf(.d(d));
endmodule
)sv";
  auto param_res = CompileSv(kBadParam, "bad_param.sv");
  EXPECT_FALSE(param_res.Ok());
  const std::string perr = FormatErrors(param_res);
  EXPECT_NE(perr.find("E3012"), std::string::npos) << perr;
  EXPECT_NE(perr.find("WIDTH"), std::string::npos) << perr;
}

// 6. CLI exit-code contract & unmodified Accellera UVM 1.2 report severities + report catcher.
TEST(SvppIeeeGotchasTest, CliExitCodesAndAccelleraUvmReports) {
  const std::filesystem::path tmp_dir =
      std::filesystem::temp_directory_path() / "svpp_ieee_gotchas_cli";
  std::filesystem::create_directories(tmp_dir);

  auto write_sv = [&](const std::string& name, const std::string& content) {
    const std::filesystem::path p = tmp_dir / name;
    std::ofstream ofs(p);
    ofs << content;
    return p;
  };

  // 6a. $fatal produces non-zero CLI exit code.
  const auto fatal_sv = write_sv("fatal_case.sv", R"sv(
module top;
  initial begin
    $fatal(1, "boom");
  end
endmodule
)sv");
  const auto fatal_res = RunSvppCli("\"" + fatal_sv.string() + "\"");
  EXPECT_NE(fatal_res.exit_code, 0) << fatal_res.output;

  // 6b. Uncaught UVM_ERROR on unmodified Accellera UVM 1.2 produces non-zero CLI exit code.
  const auto uvm_err_sv = write_sv("uvm_err_case.sv", R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;
class err_test extends uvm_test;
  `uvm_component_utils(err_test)
  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction
  virtual task run_phase(uvm_phase phase);
    phase.raise_objection(this);
    `uvm_warning("WARN_ID", "expected warning")
    `uvm_error("ERR_ID", "uncaught failure")
    phase.drop_objection(this);
  endtask
endclass
module top;
  initial run_test("err_test");
endmodule
)sv");
  const auto uvm_err_res = RunSvppCli("-uvm +UVM_NO_RELNOTES \"" + uvm_err_sv.string() + "\"");
  EXPECT_NE(uvm_err_res.exit_code, 0) << uvm_err_res.output;
  EXPECT_NE(uvm_err_res.output.find("UVM_WARNING :    1"), std::string::npos) << uvm_err_res.output;
  EXPECT_NE(uvm_err_res.output.find("UVM_ERROR :    1"), std::string::npos) << uvm_err_res.output;

  // 6c. uvm_report_catcher demoting UVM_ERROR -> UVM_INFO yields exit code 0!
  const auto uvm_catch_sv = write_sv("uvm_catch_case.sv", R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;
class demote_err_catcher extends uvm_report_catcher;
  function new(string name = "demote_err_catcher");
    super.new(name);
  endfunction
  virtual function action_e catch();
    if (get_severity() == UVM_ERROR && get_id() == "DEMOTE_ME") begin
      set_severity(UVM_INFO);
    end
    return THROW;
  endfunction
endclass
class catch_test extends uvm_test;
  `uvm_component_utils(catch_test)
  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction
  virtual task run_phase(uvm_phase phase);
    demote_err_catcher c;
    phase.raise_objection(this);
    c = new("c");
    uvm_report_cb::add(null, c);
    `uvm_error("DEMOTE_ME", "expected demoted error")
    uvm_report_cb::delete(null, c);
    phase.drop_objection(this);
  endtask
endclass
module top;
  initial run_test("catch_test");
endmodule
)sv");
  const auto uvm_catch_res = RunSvppCli("-uvm +UVM_NO_RELNOTES \"" + uvm_catch_sv.string() + "\"");
  EXPECT_EQ(uvm_catch_res.exit_code, 0) << uvm_catch_res.output;
  EXPECT_NE(uvm_catch_res.output.find("UVM_ERROR :    0"), std::string::npos)
      << uvm_catch_res.output;

  std::filesystem::remove_all(tmp_dir);
}

// 7. IEEE 1800-2023 §6.8 / §10.9.2 / §19.4: Package-scoped packed struct assignment patterns
//    inside package class methods (Accellera UVM 1.2 `uvm_reg_map_addr_range`) and module-scope
//    non-constant variable declaration initializers (`cls_t obj = new();`, `string s = "ok";`).
TEST(SvppIeeeGotchasTest, PackagePackedStructPatternAndModuleVarInit) {
  constexpr const char* kSrc = R"sv(
package range_pkg;
  typedef logic [15:0] addr_t;
  typedef struct packed {
    addr_t min_a;
    addr_t max_a;
    logic [7:0] stride;
  } range_t;

  class map_helper;
    function range_t make_range(addr_t lo, addr_t hi, logic [7:0] st);
      range_t r = '{ lo, hi, st };
      return r;
    endfunction
  endclass
endpackage

class box_c;
  int val;
  function new(int v = 77);
    val = v;
  endfunction
endclass

module top;
  import range_pkg::*;
  box_c      b = new(99);
  map_helper h = new();
  int        box_ok;
  int        struct_ok;

  initial begin
    range_t r;
    box_ok = (b != null && b.val == 99) ? 1 : 0;
    r = h.make_range(16'h0100, 16'h01FF, 8'h04);
    struct_ok = (r.min_a == 16'h0100 && r.max_a == 16'h01FF && r.stride == 8'h04) ? 1 : 0;
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "gotchas_pkg_struct_varinit.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.box_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.struct_ok"), 1u);
}

// 8. IEEE 1800-2023 §6.8 / §7.4.2: Procedural-local & class-field fixed-size unpacked arrays
//    in `initial`, `task`, and `function` — covering zero-based, parameterized `[0:N-1]`,
//    non-zero `[4:7]`, descending `[7:4]`, compound ops (`++`, `+=`), and 4-state `X` init.
TEST(SvppIeeeGotchasTest, ProceduralLocalAndClassFixedUnpackedArrays) {
  constexpr const char* kSrc = R"sv(
class arr_box;
  int asc[4:7];
  int desc[7:4];
  function int sum_box();
    asc[4] = 10;
    asc[7] = 20;
    desc[7] = 30;
    desc[4] = 40;
    return asc[4] + asc[7] + desc[7] + desc[4];
  endfunction
endclass

module top #(parameter int N = 4);
  int init_ok;
  int task_ok;
  int func_ok;
  int bounds_ok;
  int x_init_ok;
  int class_ok;

  task automatic run_task(output int ok_o);
    int hits[0:N-1];
    for (int i = 0; i < N; i++) hits[i] = 0;
    hits[0] = 10;
    hits[1]++;
    hits[2] += 5;
    hits[3] = hits[0] + hits[1] + hits[2];
    ok_o = (hits[0] == 10 && hits[1] == 1 && hits[2] == 5 && hits[3] == 16) ? 1 : 0;
  endtask

  function automatic int run_func();
    int a[4];
    a[0] = 7;
    a[1] = a[0] + 3;
    a[2] = a[1] * 2;
    return a[2];
  endfunction

  initial begin
    logic [31:0] mem[0:3];
    int shifted[4:7];
    int rev[7:4];
    automatic arr_box box = new();

    x_init_ok = ($isunknown(mem[0]) && $isunknown(mem[3])) ? 1 : 0;
    mem[0] = 32'hDEAD_BEEF;
    mem[1] = 32'h1234_5678;
    init_ok = (mem[0] == 32'hDEAD_BEEF && mem[1] == 32'h1234_5678) ? 1 : 0;

    run_task(task_ok);
    func_ok = (run_func() == 20) ? 1 : 0;

    shifted[4] = 11;
    shifted[7] = 22;
    rev[7] = 33;
    rev[4] = 44;
    bounds_ok = (shifted[4] == 11 && shifted[7] == 22 && rev[7] == 33 && rev[4] == 44) ? 1 : 0;

    class_ok = (box.sum_box() == 100) ? 1 : 0;
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "gotchas_local_fixed_unpacked_arrays.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.x_init_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.init_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.task_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.func_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.bounds_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.class_ok"), 1u);
}

TEST(SvppIeeeGotchasTest, InterfaceClassImplementsExtraBasesAndClassImports) {
  constexpr const char* kOkSrc = R"sv(
package helper_pkg;
  localparam int MAGIC_ADD = 7;
  function automatic int pkg_inc(int v);
    return v + MAGIC_ADD;
  endfunction
endpackage

interface class IBaseA;
  pure virtual function int get_a();
endclass

interface class IBaseB;
  pure virtual function int get_b();
endclass

interface class ICombined extends IBaseA, IBaseB;
  pure virtual function int get_sum();
endclass

class ImplClass implements ICombined;
  import helper_pkg::*;
  int val;
  function new(int v = 10);
    val = v;
  endfunction
  virtual function int get_a();
    return val;
  endfunction
  virtual function int get_b();
    return pkg_inc(val);
  endfunction
  virtual function int get_sum();
    return get_a() + get_b();
  endfunction
endclass

module top;
  int cast_ok;
  int sum_val;
  initial begin
    automatic ImplClass obj = new(5);
    ICombined ic;
    IBaseA ia;
    cast_ok = ($cast(ic, obj) && $cast(ia, obj)) ? 1 : 0;
    sum_val = ic.get_sum();
    $finish;
  end
endmodule
)sv";

  auto ok_res = CompileSv(kOkSrc, "iface_class_ok.sv");
  ASSERT_TRUE(ok_res.Ok()) << FormatErrors(ok_res);
  Kernel k(*ok_res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*ok_res.design, k, "top.cast_ok"), 1u);
  EXPECT_EQ(ReadU64(*ok_res.design, k, "top.sum_val"), 17u);

  // Concrete class missing a pure virtual method from an implemented `interface class` fails.
  constexpr const char* kMissingImplSrc = R"sv(
interface class IFoo;
  pure virtual function int foo();
endclass
class BadImpl implements IFoo;
  function new(); endfunction
endclass
module top;
  BadImpl b;
  initial begin b = new(); $finish; end
endmodule
)sv";
  auto bad_res = CompileSv(kMissingImplSrc, "iface_class_missing.sv");
  EXPECT_FALSE(bad_res.Ok());
}

TEST(SvppIeeeGotchasTest, UnpackedArrayDynamicBitPartSelectNba) {
  constexpr const char* kSrc = R"sv(
module top;
  logic clk = 0;
  logic rst = 1;
  logic [31:0] mem [0:3];
  logic [1:0] addr = 2'd0;
  logic [1:0] byte_idx = 2'd0;
  logic [4:0] bit_idx = 5'd0;
  logic [7:0] wdata = 8'h00;
  logic do_byte = 1'b0;
  logic do_bit = 1'b0;
  logic [31:0] out0, out1;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    if (rst) begin
      mem[0] <= 32'h0000_0000;
      mem[1] <= 32'h0000_0000;
      mem[2] <= 32'h0000_0000;
      mem[3] <= 32'h0000_0000;
    end else begin
      if (do_byte) begin
        mem[addr][byte_idx * 8 +: 8] <= wdata;
      end
      if (do_bit) begin
        mem[addr][bit_idx] <= 1'b1;
      end
    end
  end

  initial begin
    @(negedge clk);
    rst = 1'b0;

    // Write bytes 1 and 3 of mem[2] using dynamic indexed part-select NBA.
    @(negedge clk);
    addr = 2'd2; byte_idx = 2'd1; wdata = 8'hAB; do_byte = 1'b1; do_bit = 1'b0;
    @(negedge clk);
    addr = 2'd2; byte_idx = 2'd3; wdata = 8'hCD; do_byte = 1'b1; do_bit = 1'b0;

    // Set bit 20 of mem[2] using dynamic bit-select NBA.
    @(negedge clk);
    addr = 2'd2; bit_idx = 5'd20; do_byte = 1'b0; do_bit = 1'b1;

    // X-index on part-select and bit-select must be a no-op (IEEE 1800 §7.4.6).
    @(negedge clk);
    addr = 2'd2; byte_idx = 2'bxx; bit_idx = 5'bxxxxx; wdata = 8'hFF; do_byte = 1'b1; do_bit = 1'b1;

    // X-index on array index must also be a no-op.
    @(negedge clk);
    addr = 2'bxx; byte_idx = 2'd0; wdata = 8'h55; do_byte = 1'b1; do_bit = 1'b0;

    @(negedge clk);
    do_byte = 1'b0; do_bit = 1'b0;
    out0 = mem[2];
    out1 = mem[0];
    $display("MEM2=%08h MEM0=%08h", out0, out1);
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "array_dyn_nba.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);

  Kernel scalar_k(*res.design,
                  svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuScalar});
  auto srun = scalar_k.Run();
  ASSERT_TRUE(srun.has_value()) << srun.error().Format();
  EXPECT_EQ(srun->stdout_text, "MEM2=cd10ab00 MEM0=00000000\n");

  Kernel par_k(*res.design, svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuParallel,
                                                  .threads = 4});
  auto prun = par_k.Run();
  ASSERT_TRUE(prun.has_value()) << prun.error().Format();
  EXPECT_EQ(prun->stdout_text, srun->stdout_text);
}

TEST(SvppIeeeGotchasTest, WideDivModAndArbitraryWidthPow) {
  constexpr const char* kSrc = R"sv(
module top;
  logic [127:0] a128, b128, c128, q128, r128, div0, xdiv, p128, exp128;
  logic signed [127:0] sa128, sb128, sq128, sr128;
  logic [7:0] p8;
  logic signed [7:0] sp8;
  logic [127:0] big_num, big_den, big_q, big_r;

  initial begin
    a128 = 128'd100;
    b128 = 128'd10;
    c128 = 128'd7;
    q128 = a128 / b128;
    r128 = a128 % c128;
    div0 = a128 / 128'd0;
    xdiv = (128'd100 | 128'hx) / 128'd10;

    // Signed 128-bit division and remainder (truncation toward zero, remainder takes dividend sign).
    sa128 = -128'sd100;
    sb128 = 128'sd7;
    sq128 = sa128 / sb128;
    sr128 = sa128 % sb128;

    // Unsigned 128-bit division with MSB-set divisor (>= 2^127).
    big_num = (128'd1 << 127) + 128'd42;
    big_den = (128'd1 << 127);
    big_q = big_num / big_den;
    big_r = big_num % big_den;

    // Arbitrary-width modular exponentiation-by-squaring (no 64-iter cap or 64-bit truncation).
    p8 = 8'd3 ** 8'd65;
    sp8 = (-8'sd1) ** 8'd65;
    p128 = 128'd2 ** 128'd64;
    exp128 = 128'd1 << 64;

    $display("Q=%0d R=%0d DIV0_X=%0d XDIV_X=%0d", q128, r128, $isunknown(div0), $isunknown(xdiv));
    $display("SQ=%0d SR=%0d BIGQ=%0d BIGR=%0d", sq128, sr128, big_q, big_r);
    $display("P8=%0d SP8=%0d P128_EQ=%0d POW0=%0d", p8, sp8, (p128 === exp128), (128'd0 ** 128'd0));
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "wide_div_mod_pow.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  Kernel k(*res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text,
            "Q=10 R=2 DIV0_X=1 XDIV_X=1\n"
            "SQ=-14 SR=-2 BIGQ=1 BIGR=42\n"
            "P8=3 SP8=-1 P128_EQ=1 POW0=1\n");
}

TEST(SvppIeeeGotchasTest, Ieee1800BitwiseShiftWildcardProcLhsAndCaseDefault) {
  constexpr const char* kSrc = R"sv(
module top;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pair_t;

  logic [7:0] bw_and, bw_or;
  logic signed [7:0] s_in, s_ashr;
  logic [3:0] u_sh;
  logic w_eq1, w_eq0, w_neq1, in_hit, in_miss;
  logic [7:0] desc_arr [3:0] = '{8'hAA, 8'hBB, 8'hCC, 8'hDD};
  logic cout;
  logic [7:0] sum;
  pair_t p;
  logic [15:0] sl_vec;
  logic [7:0] case_out;
  logic [1:0] sel;

  initial begin
    // 1. Mixed signed/unsigned bitwise extension (IEEE 1800 §11.8.2): unsigned context zero-extends!
    bw_and = 4'sb1111 & 8'hff;
    bw_or  = 4'sb1111 | 8'h00;

    // 2. Signed arithmetic right shift by unsigned shift amount (RHS is self-determined).
    s_in = -8'sd16;
    u_sh = 4'd2;
    s_ashr = s_in >>> u_sh;

    // 3. Wildcard equality `==?`, `!=?`, and `inside`.
    w_eq1  = (4'b1010 ==? 4'b1?1x);
    w_eq0  = (4'b1000 ==? 4'b1?1?);
    w_neq1 = (4'b1000 !=? 4'b1?1?);
    in_hit = (8'h35 inside {8'h10, [8'h30:8'h3f], 8'b1???_0000});
    in_miss = (8'h25 inside {8'h10, [8'h30:8'h3f]});

    // 4. Procedural LHS: concatenation `{cout, sum}`, struct member, and bit/part-select slice.
    {cout, sum} = 8'hF0 + 8'h25;
    p = '0;
    p.hi = 8'h5A;
    p.lo = 8'hC3;
    sl_vec = 16'h0000;
    sl_vec[11:4] = 8'h7E;

    // 5. `case` `default:` with local variable declaration.
    sel = 2'd3;
    case (sel)
      2'd0: case_out = 8'h11;
      2'd1: case_out = 8'h22;
      default: begin
        automatic logic [7:0] tmp_def = 8'h96;
        case_out = tmp_def;
      end
    endcase

    $display("BW=%02h,%02h ASHR=%0d WILD=%0d,%0d,%0d,%0d,%0d",
             bw_and, bw_or, s_ashr, w_eq1, w_eq0, w_neq1, in_hit, in_miss);
    $display("DESC=%02h,%02h,%02h,%02h", desc_arr[3], desc_arr[2], desc_arr[1], desc_arr[0]);
    $display("LHS=%0d,%02h,%04h,%04h DEF=%02h", cout, sum, p, sl_vec, case_out);
    $finish;
  end
endmodule
)sv";

  auto res = CompileSv(kSrc, "ieee1800_parity.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  Kernel k(*res.design);
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text,
            "BW=0f,0f ASHR=-4 WILD=1,0,1,1,0\n"
            "DESC=aa,bb,cc,dd\n"
            "LHS=1,15,5ac3,07e0 DEF=96\n");
}

}  // namespace
