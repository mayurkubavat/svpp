/// @file svpp_fastpath_4s_slice_test.cpp
/// @brief Comprehensive verification of Phase 4 Stream 4A:
///        1. Narrow (`<= 64`-bit) 4-state planar `StateBuffer` helpers & layout certificate.
///        2. 4-state `<= 64`-bit fast-path operators, X/Z propagation, `case`/`casez`/`casex`,
///           `SliceIrExpr`, `ConcatIrExpr`, `CastIrExpr`, `cont_net_target`, and 2-state X-loss.
///        3. Per-signal procedural force guard & runtime `ExternalForce`/`ExternalForceSlice`/
///           `ExternalRelease` intra-block overlay blending across 2-state and 4-state fast paths.
///        4. X-prop and `unique`/`priority` qualifier bypass parity.
///        5. Word-wise dual-plane `ExtractSlice`, `ExtractClippedSlice`, and `ApplySliceWrite`
///           boundary and randomized parity against a bit-by-bit reference oracle (widths 1..600).

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "kernel_internal.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Bit4;
using svpp::Logic4;
using svpp::SignalId;
using svpp::StateBuffer;
using svpp::frontend::CompileString;
using svpp::ir::PartitionPlan;
using svpp::ir::SimDesign;
using svpp::sim::BackendKind;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;
using svpp::sim::RunResult;
using svpp::sim::XPropMode;

struct RunSnapshot {
  RunResult result;
  std::vector<Logic4> signals;
  uint64_t fastpath_evals = 0;
};

RunSnapshot RunDesign(const SimDesign& design, BackendKind backend, uint32_t threads,
                      XPropMode xprop = XPropMode::kOff, bool warn_two_state = false) {
  RunOptions opts;
  opts.backend = backend;
  opts.threads = threads;
  opts.xprop.mode = xprop;
  opts.xprop.warn_two_state = warn_two_state;
  Kernel kernel(design, opts);
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  RunSnapshot snap;
  if (res.has_value()) {
    snap.result = std::move(*res);
  }
  snap.fastpath_evals = kernel.FastPathEvalCount();
  snap.signals.reserve(design.signals.size());
  for (size_t i = 0; i < design.signals.size(); ++i) {
    snap.signals.push_back(
        kernel.State().ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
  }
  return snap;
}

void ExpectSignalsMatch(const SimDesign& design, const RunSnapshot& a, const RunSnapshot& b) {
  ASSERT_EQ(a.signals.size(), b.signals.size());
  for (size_t i = 0; i < a.signals.size(); ++i) {
    EXPECT_EQ(a.signals[i], b.signals[i]) << "Mismatch on signal " << design.signals[i].full_path;
  }
}

Logic4 ParseLit(std::string_view sv) {
  const auto parsed = Logic4::ParseSvLiteral(sv);
  EXPECT_TRUE(parsed.has_value()) << "Bad literal: " << sv;
  return parsed.value_or(Logic4::AllX(1));
}

// =============================================================================
// 1. StateBuffer Narrow 64-Bit Unchecked Planar & Force-Blend Helpers
// =============================================================================

TEST(SvppFastpath4sSliceTest, StateBufferNarrow64AndForceBlendHelpers) {
  StateBuffer buf;
  const SignalId s_2s = buf.AddSignal(20u, false, false, Logic4::FromU64(20u, 0xA5A5Au, false));
  const SignalId s_32 = buf.AddSignal(32u, false, true, ParseLit("32'h1234_x5z6"));
  const SignalId s_48 = buf.AddSignal(48u, true, true, ParseLit("48'hABxz_CDEF_0123"));
  const SignalId s_64 = buf.AddSignal(64u, false, true, ParseLit("64'hF0E1_D2C3_B4A5_9687"));
  const SignalId s_128 = buf.AddSignal(128u, false, true, Logic4::Zero(128u, false));
  ASSERT_TRUE(s_2s.IsValid() && s_32.IsValid() && s_48.IsValid() && s_64.IsValid() &&
              s_128.IsValid());

  const auto cert = buf.BuildLayoutCertificate();
  ASSERT_TRUE(cert.has_value());
  EXPECT_TRUE(cert->valid);
  EXPECT_TRUE(cert->Covers(buf));

  // Unforced reads.
  EXPECT_FALSE(buf.IsForcedUnchecked(s_48));
  const auto u48 = buf.ReadUnforcedU64Unchecked(s_48);
  const auto ref48 = buf.ReadEffective(s_48).value();
  EXPECT_EQ(static_cast<uint32_t>(u48.val), ref48.ValWords()[0]);
  EXPECT_EQ(static_cast<uint32_t>(u48.val >> 32u), ref48.ValWords()[1]);
  EXPECT_EQ(static_cast<uint32_t>(u48.xz), ref48.XzWords()[0]);
  EXPECT_EQ(static_cast<uint32_t>(u48.xz >> 32u), ref48.XzWords()[1]);
  EXPECT_EQ(buf.ReadEffectiveU64Unchecked(s_48).val, u48.val);
  EXPECT_EQ(buf.ReadEffectiveU64Unchecked(s_48).xz, u48.xz);

  // Force slice across the 32-bit word boundary [28..35] on 48-bit signal with 4-state pattern.
  const Logic4 force_pat = ParseLit("8'b10xz_01zx");
  ASSERT_TRUE(buf.ForceSlice(s_48, 28u, 8u, force_pat).has_value());
  EXPECT_TRUE(buf.IsForcedUnchecked(s_48));
  EXPECT_FALSE(buf.IsForcedUnchecked(s_64));

  const auto eff48 = buf.ReadEffectiveU64Unchecked(s_48);
  const auto ref_eff48 = buf.ReadEffective(s_48).value();
  EXPECT_EQ(static_cast<uint32_t>(eff48.val), ref_eff48.ValWords()[0]);
  EXPECT_EQ(static_cast<uint32_t>(eff48.val >> 32u), ref_eff48.ValWords()[1]);
  EXPECT_EQ(static_cast<uint32_t>(eff48.xz), ref_eff48.XzWords()[0]);
  EXPECT_EQ(static_cast<uint32_t>(eff48.xz >> 32u), ref_eff48.XzWords()[1]);

  // BlendForcedU64Unchecked must preserve forced bits [28..35] while taking driven bits elsewhere.
  const uint64_t new_driven_v = 0x0000'5555'AAAA'5555ULL;
  const uint64_t new_driven_x = 0x0000'0000'0000'00F0ULL;
  const auto blended48 = buf.BlendForcedU64Unchecked(s_48, new_driven_v, new_driven_x);
  ASSERT_TRUE(
      buf.Deposit(s_48, Logic4::FromPlanesSpan(
                            48u, true,
                            std::array<uint32_t, 2>{static_cast<uint32_t>(new_driven_v),
                                                    static_cast<uint32_t>(new_driven_v >> 32u)},
                            std::array<uint32_t, 2>{static_cast<uint32_t>(new_driven_x),
                                                    static_cast<uint32_t>(new_driven_x >> 32u)}))
          .has_value());
  const auto after_dep48 = buf.ReadEffectiveU64Unchecked(s_48);
  EXPECT_EQ(blended48.val, after_dep48.val);
  EXPECT_EQ(blended48.xz, after_dep48.xz);

  // 2-state <=32b partial slice force & blend helpers.
  ASSERT_TRUE(buf.ForceSlice(s_2s, 4u, 8u, Logic4::FromU64(8u, 0xC3u, false)).has_value());
  EXPECT_EQ(buf.ReadTwoStateEffectiveWordUnchecked(s_2s), (0xA5A5Au & ~0x0FF0u) | 0x0C30u);
  EXPECT_EQ(buf.BlendForcedWordUnchecked(s_2s, 0xFFFFFu), (0xFFFFFu & ~0x0FF0u) | 0x0C30u);

  ASSERT_TRUE(buf.Release(s_48).has_value());
  ASSERT_TRUE(buf.Release(s_2s).has_value());
  EXPECT_FALSE(buf.IsForcedUnchecked(s_48));
  EXPECT_FALSE(buf.HasAnyActiveForce());
  EXPECT_EQ(buf.ReadEffectiveU64Unchecked(s_48).val, new_driven_v);
  EXPECT_EQ(buf.ReadEffectiveU64Unchecked(s_48).xz, new_driven_x);
}

// =============================================================================
// 2. All 4-State <=64-Bit Operators & X/Z Edge Cases (Scalar vs Parallel vs Oracle)
// =============================================================================

TEST(SvppFastpath4sSliceTest, FourStateOperatorsAndXZEdgeCasesParity) {
  std::string sv = R"(
module op_lane (
  input  logic               clk,
  input  logic        [7:0]  a8,
  input  logic        [7:0]  b8,
  input  logic signed [7:0]  sa8,
  input  logic signed [7:0]  sb8,
  input  logic        [47:0] a48,
  input  logic        [47:0] b48,
  input  logic signed [63:0] s64,
  input  logic        [63:0] u64,
  input  logic        [3:0]  sh,
  input  logic        [1:0]  sel,
  output logic        [7:0]  o_uplus,
  output logic        [7:0]  o_uminus,
  output logic        [7:0]  o_bnot,
  output logic               o_lnot,
  output logic               o_red_and,
  output logic               o_red_nand,
  output logic               o_red_or,
  output logic               o_red_nor,
  output logic               o_red_xor,
  output logic               o_red_xnor,
  output logic        [7:0]  o_add,
  output logic        [7:0]  o_sub,
  output logic        [47:0] o_mul48,
  output logic        [7:0]  o_band,
  output logic        [7:0]  o_bor,
  output logic        [7:0]  o_bxor,
  output logic        [7:0]  o_bxnor,
  output logic        [47:0] o_shl48,
  output logic        [47:0] o_shr48,
  output logic signed [7:0]  o_ashr_s8,
  output logic signed [63:0] o_ashr_s64,
  output logic               o_land,
  output logic               o_lor,
  output logic               o_impl,
  output logic               o_iff,
  output logic               o_eq,
  output logic               o_neq,
  output logic               o_ceq,
  output logic               o_cneq,
  output logic               o_weq,
  output logic               o_wneq,
  output logic               o_slt,
  output logic               o_sle,
  output logic               o_ugt,
  output logic               o_uge,
  output logic        [7:0]  o_tern,
  output logic        [63:0] o_fill,
  output logic        [63:0] o_ff64
);
  always_comb begin
    o_uplus    = +a8;
    o_uminus   = -a8;
    o_bnot     = ~a8;
    o_lnot     = !a8;
    o_red_and  = &a8;
    o_red_nand = ~&a8;
    o_red_or   = |a8;
    o_red_nor  = ~|a8;
    o_red_xor  = ^a8;
    o_red_xnor = ~^a8;

    o_add      = a8 + b8;
    o_sub      = a8 - b8;
    o_mul48    = a48 * b48;
    o_band     = a8 & b8;
    o_bor      = a8 | b8;
    o_bxor     = a8 ^ b8;
    o_bxnor    = a8 ~^ b8;

    o_shl48    = a48 << sh;
    o_shr48    = a48 >> sh;
    o_ashr_s8  = sa8 >>> sh;
    o_ashr_s64 = s64 >>> sh;

    o_land     = a8 && b8;
    o_lor      = a8 || b8;
    o_impl     = a8 -> b8;
    o_iff      = a8 <-> b8;

    o_eq       = (a8 == b8);
    o_neq      = (a8 != b8);
    o_ceq      = (a8 === b8);
    o_cneq     = (a8 !== b8);
    o_weq      = (a8 ==? b8);
    o_wneq     = (a8 !=? b8);
    o_slt      = (sa8 < sb8);
    o_sle      = (sa8 <= sb8);
    o_ugt      = (u64 > 64'h8000_0000_0000_0000);
    o_uge      = (u64 >= 64'h8000_0000_0000_0000);

    o_tern     = sel[0] ? a8 : b8;
    if (sel === 2'b00) begin
      o_fill = '0;
    end else if (sel === 2'b01) begin
      o_fill = '1;
    end else if (sel === 2'b10) begin
      o_fill = 'x;
    end else begin
      o_fill = 'z;
    end
  end

  always_ff @(posedge clk) begin
    o_ff64 <= u64 + {16'h0001, o_mul48};
  end
endmodule

module top;
  logic               clk = 0;
  logic        [7:0]  a8, b8;
  logic signed [7:0]  sa8, sb8;
  logic        [47:0] a48, b48;
  logic signed [63:0] s64;
  logic        [63:0] u64;
  logic        [3:0]  sh;
  logic        [1:0]  sel;
  always #5 clk = ~clk;
)";
  constexpr int kLanes = 24;
  for (int i = 0; i < kLanes; ++i) {
    sv += fmt::format(
        "  logic [7:0]  uplus_{0}, uminus_{0}, bnot_{0}, add_{0}, sub_{0}, band_{0}, bor_{0}, "
        "bxor_{0}, bxnor_{0}, tern_{0};\n"
        "  logic        lnot_{0}, rand_{0}, rnand_{0}, ror_{0}, rnor_{0}, rxor_{0}, rxnor_{0}, "
        "land_{0}, lor_{0}, impl_{0}, iff_{0}, eq_{0}, neq_{0}, ceq_{0}, cneq_{0}, weq_{0}, "
        "wneq_{0}, slt_{0}, sle_{0}, ugt_{0}, uge_{0};\n"
        "  logic [47:0] mul48_{0}, shl48_{0}, shr48_{0};\n"
        "  logic signed [7:0] ashr_s8_{0};\n"
        "  logic signed [63:0] ashr_s64_{0};\n"
        "  logic [63:0] fill_{0}, ff64_{0};\n"
        "  op_lane u_{0} (.clk(clk), .a8(a8), .b8(b8), .sa8(sa8), .sb8(sb8), .a48(a48), "
        ".b48(b48), .s64(s64), .u64(u64), .sh(sh), .sel(sel), .o_uplus(uplus_{0}), "
        ".o_uminus(uminus_{0}), .o_bnot(bnot_{0}), .o_lnot(lnot_{0}), .o_red_and(rand_{0}), "
        ".o_red_nand(rnand_{0}), .o_red_or(ror_{0}), .o_red_nor(rnor_{0}), .o_red_xor(rxor_{0}), "
        ".o_red_xnor(rxnor_{0}), .o_add(add_{0}), .o_sub(sub_{0}), .o_mul48(mul48_{0}), "
        ".o_band(band_{0}), .o_bor(bor_{0}), .o_bxor(bxor_{0}), .o_bxnor(bxnor_{0}), "
        ".o_shl48(shl48_{0}), .o_shr48(shr48_{0}), .o_ashr_s8(ashr_s8_{0}), "
        ".o_ashr_s64(ashr_s64_{0}), .o_land(land_{0}), .o_lor(lor_{0}), .o_impl(impl_{0}), "
        ".o_iff(iff_{0}), .o_eq(eq_{0}), .o_neq(neq_{0}), .o_ceq(ceq_{0}), .o_cneq(cneq_{0}), "
        ".o_weq(weq_{0}), .o_wneq(wneq_{0}), .o_slt(slt_{0}), .o_sle(sle_{0}), .o_ugt(ugt_{0}), "
        ".o_uge(uge_{0}), .o_tern(tern_{0}), .o_fill(fill_{0}), .o_ff64(ff64_{0}));\n",
        i);
  }
  sv += R"(
  initial begin
    // Phase 1: Known 48/64-bit arithmetic, signed negative >>>, comparisons.
    a8  = 8'hA5;
    b8  = 8'h3C;
    sa8 = -8'sd12;
    sb8 = 8'sd5;
    a48 = 48'h0001_0002_0003;
    b48 = 48'h0000_0000_0005;
    s64 = -64'sd256;
    u64 = 64'h8000_0000_0000_0005;
    sh  = 4'd4;
    sel = 2'b01;
    #10;
    $display("P1 add=%02h sub=%02h mul=%012h ashr8=%02h ashr64=%016h slt=%0b ugt=%0b fill=%016h ff=%016h",
             add_0, sub_0, mul48_0, ashr_s8_0, ashr_s64_0, slt_0, ugt_0, fill_0, ff64_0);

    // Phase 2: X/Z propagation, controlling 0&X=0, 1|X=1, T-merge (Z/Z->X), ==? wildcard, signed Z >>>.
    a8  = 8'b0101_xz10;
    b8  = 8'b0100_zz10;
    sa8 = 8'sbz010_1100;
    sb8 = 8'sb0000_0001;
    s64 = 64'sbx000_0000_0000_0000_0000_0000_0000_0000_0000_0000_0000_0000_0000_0000_0000_1111;
    sh  = 4'd3;
    sel = 2'b1x;
    #10;
    $display("P2 bnot=%b band=%b bor=%b bxor=%b eq=%b weq=%b tern=%b ashr8=%b ashr64=%b rand=%b ror=%b rxor=%b",
             bnot_0, band_0, bor_0, bxor_0, eq_0, weq_0, tern_0, ashr_s8_0, ashr_s64_0[63:60],
             rand_0, ror_0, rxor_0);

    // Phase 3: Unknown shift amount -> all-X; {0, X} vs {1, X} logical truthiness; fill 'z.
    a8  = 8'b0000_000x;
    b8  = 8'b0000_001x;
    sh  = 4'b00x1;
    sel = 2'b11;
    #10;
    $display("P3 land=%b lor=%b impl=%b iff=%b lnot=%b shl=%b fill=%b",
             land_0, lor_0, impl_0, iff_0, lnot_0, shl48_0[3:0], fill_0[3:0]);
    $finish;
  end
endmodule
)";

  auto design = CompileString("fp4s_ops.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  int fp4s_count = 0;
  for (size_t i = 0; i < design->processes.size(); ++i) {
    if (plan.four_state_narrow_cone_eligible[i]) {
      ++fp4s_count;
    }
  }
  EXPECT_GE(fp4s_count, kLanes * 2);

  const RunSnapshot scalar = RunDesign(*design, BackendKind::kCpuScalar, 1u);
  const RunSnapshot parallel = RunDesign(*design, BackendKind::kCpuParallel, 4u);

  EXPECT_GT(scalar.fastpath_evals, 0u);
  EXPECT_GT(parallel.fastpath_evals, 0u);
  EXPECT_EQ(scalar.result.stdout_text, parallel.result.stdout_text);
  ExpectSignalsMatch(*design, scalar, parallel);

  // Verify exact oracle expectations on all 3 phases.
  EXPECT_NE(scalar.result.stdout_text.find(
                "P1 add=e1 sub=69 mul=0005000a000f ashr8=ff ashr64=fffffffffffffff0 slt=1 ugt=1 "
                "fill=ffffffffffffffff ff=80010005000a0014"),
            std::string::npos)
      << scalar.result.stdout_text;
  EXPECT_NE(scalar.result.stdout_text.find(
                "P2 bnot=1010xx01 band=0100xx10 bor=0101xx10 bxor=0001xx00 eq=0 weq=0 "
                "tern=010xxx10 ashr8=zzzz0101 ashr64=xxxx rand=0 ror=1 rxor=x"),
            std::string::npos)
      << scalar.result.stdout_text;
  EXPECT_NE(
      scalar.result.stdout_text.find("P3 land=x lor=1 impl=1 iff=x lnot=x shl=xxxx fill=zzzz"),
      std::string::npos)
      << scalar.result.stdout_text;
}

// =============================================================================
// 3. `case` / `casez` / `casex` with X/Z Patterns, Width & Signedness
// =============================================================================

TEST(SvppFastpath4sSliceTest, CaseCasezCasexWidthAndSignednessParity) {
  const std::string sv = R"(
module top;
  logic        [3:0] sel = 4'b0000;
  logic signed [3:0] ssel = -4'sd2;
  logic        [7:0] out_case, out_casez, out_casex, out_scase;

  always_comb begin
    case (sel)
      4'b10x0: out_case = 8'h11;
      4'b10z0: out_case = 8'h22;
      4'b1010: out_case = 8'h33;
      default: out_case = 8'hFF;
    endcase

    casez (sel)
      4'b10?0: out_casez = 8'h44;
      4'b10x0: out_casez = 8'h55;
      default: out_casez = 8'hEE;
    endcase

    casex (sel)
      4'b01x1: out_casex = 8'h66;
      4'b10?0: out_casex = 8'h77;
      default: out_casex = 8'hDD;
    endcase

    case (ssel)
      -8'sd2:  out_scase = 8'hA1;
      8'sd14:  out_scase = 8'hA2;
      default: out_scase = 8'hAF;
    endcase
  end

  initial begin
    #1 $display("T0 case=%02h casez=%02h casex=%02h scase=%02h",
                out_case, out_casez, out_casex, out_scase);
    sel = 4'b10x0;
    #1 $display("T1 case=%02h casez=%02h casex=%02h", out_case, out_casez, out_casex);
    sel = 4'b10z0;
    #1 $display("T2 case=%02h casez=%02h casex=%02h", out_case, out_casez, out_casex);
    sel = 4'b0101;
    #1 $display("T3 case=%02h casez=%02h casex=%02h", out_case, out_casez, out_casex);
    sel = 4'b01x0;
    #1 $display("T4 case=%02h casez=%02h casex=%02h", out_case, out_casez, out_casex);
    $finish;
  end
endmodule
)";

  auto design = CompileString("fp4s_case.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  bool any_fp4s = false;
  for (bool b : plan.four_state_narrow_cone_eligible) {
    any_fp4s = any_fp4s || b;
  }
  EXPECT_TRUE(any_fp4s);

  const RunSnapshot scalar = RunDesign(*design, BackendKind::kCpuScalar, 1u);
  const RunSnapshot parallel = RunDesign(*design, BackendKind::kCpuParallel, 4u);
  EXPECT_GT(scalar.fastpath_evals, 0u);
  EXPECT_EQ(scalar.result.stdout_text, parallel.result.stdout_text);
  ExpectSignalsMatch(*design, scalar, parallel);

  // T0: ssel=-2 matches signed -8'sd2 -> A1.
  // T1: sel=4'b10x0 -> case matches 10x0 (11), casez matches 10?0 (44), casex matches 10?0 (77).
  // T2: sel=4'b10z0 -> case matches 10z0 (22), casez matches 10?0 (44), casex matches 10?0 (77).
  // T3: sel=4'b0101 -> case default (ff), casez default (ee), casex matches 01x1 (66).
  // T4: sel=4'b01x0 -> case default (ff), casez default (ee), casex default (dd).
  EXPECT_NE(scalar.result.stdout_text.find("T0 case=ff casez=ee casex=dd scase=a1"),
            std::string::npos)
      << scalar.result.stdout_text;
  EXPECT_NE(scalar.result.stdout_text.find("T1 case=11 casez=44 casex=77"), std::string::npos)
      << scalar.result.stdout_text;
  EXPECT_NE(scalar.result.stdout_text.find("T2 case=22 casez=44 casex=77"), std::string::npos)
      << scalar.result.stdout_text;
  EXPECT_NE(scalar.result.stdout_text.find("T3 case=ff casez=ee casex=66"), std::string::npos)
      << scalar.result.stdout_text;
  EXPECT_NE(scalar.result.stdout_text.find("T4 case=ff casez=ee casex=dd"), std::string::npos)
      << scalar.result.stdout_text;
}

// =============================================================================
// 4. SliceIrExpr, ConcatIrExpr, CastIrExpr, `assign wire`, & 2-State X-Loss
// =============================================================================

TEST(SvppFastpath4sSliceTest, SliceConcatCastContNetAndTwoStateXLoss) {
  const std::string sv = R"(
module top;
  typedef bit [15:0] u16_t;
  logic [47:0] desc_vec = 48'hCAFE_BABE_1234;
  logic [0:15] asc_vec  = 16'h9A5C;
  logic [5:0]  idx      = 6'd4;
  logic [7:0]  sl_const, sl_dyn, sl_oob, sl_unk;
  logic [3:0]  sl_asc;
  logic [63:0] cat64;
  logic [15:0] cast_signed_ext, cast_unsigned_ext, cast_2s;
  bit   [7:0]  two_state_dst;
  logic [7:0]  two_state_echo;

  wire [47:0] wire_sum;
  wire [7:0]  wire_multi;

  assign wire_sum = {desc_vec[31:0], 16'h00FF} + 48'h1;
  assign wire_multi = (idx === 6'd4) ? 8'hA5 : 8'bz;
  assign wire_multi = (idx === 6'd4) ? 8'bz  : 8'h3C;

  always_comb begin
    sl_const = desc_vec[11:4];
    sl_dyn   = desc_vec[idx +: 8];
    sl_oob   = desc_vec[44 +: 8];
    sl_unk   = desc_vec[({2'b00, (idx === 6'd4) ? 4'b0x00 : 4'd0}) +: 8];
    sl_asc   = asc_vec[4 +: 4];
    cat64    = {16'hDEAD, desc_vec[47:16], 16'hBEEF};

    cast_signed_ext   = 16'(signed'(8'hF2));
    cast_unsigned_ext = 16'(unsigned'(8'hF2));
    cast_2s           = u16_t'(16'hA5x0);

    // Write 4-state X/Z to 2-state signal and read it back inside the same block!
    two_state_dst  = 8'b1010_xz01;
    two_state_echo = two_state_dst;
  end

  initial begin
    #2;
    $display("SL c=%02h d=%02h oob=%b unk=%b asc=%01h cat=%016h",
             sl_const, sl_dyn, sl_oob, sl_unk, sl_asc, cat64);
    $display("CAST se=%04h ue=%04h c2=%04h wsum=%012h wm=%02h ts=%02h echo=%02h",
             cast_signed_ext, cast_unsigned_ext, cast_2s, wire_sum, wire_multi,
             two_state_dst, two_state_echo);
    idx = 6'd8;
    #2;
    $display("T4 d=%02h unk=%02h wm=%02h", sl_dyn, sl_unk, wire_multi);
    $finish;
  end
endmodule
)";

  auto design = CompileString("fp4s_slice_concat_cast.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  int fp4s_cont_net = 0;
  int fp4s_comb = 0;
  for (size_t i = 0; i < design->processes.size(); ++i) {
    if (plan.four_state_narrow_cone_eligible[i]) {
      if (design->processes[i].cont_net_target.has_value()) {
        ++fp4s_cont_net;
      } else if (plan.parallel_comb_eligible[i]) {
        ++fp4s_comb;
      }
    }
  }
  EXPECT_GE(fp4s_cont_net, 3) << "All 3 `assign wire` processes must qualify for 4s narrow path";
  EXPECT_GE(fp4s_comb, 1);

  const RunSnapshot scalar = RunDesign(*design, BackendKind::kCpuScalar, 1u, XPropMode::kOff, true);
  const RunSnapshot parallel =
      RunDesign(*design, BackendKind::kCpuParallel, 4u, XPropMode::kOff, true);

  EXPECT_GT(scalar.fastpath_evals, 0u);
  EXPECT_EQ(scalar.result.stdout_text, parallel.result.stdout_text);
  EXPECT_GT(scalar.result.xprop_2state_losses, 0u)
      << "4-state fast path must preserve WarnTwoStateXLoss on 2-state signal targets";
  EXPECT_EQ(scalar.result.xprop_2state_losses, parallel.result.xprop_2state_losses);
  ExpectSignalsMatch(*design, scalar, parallel);

  EXPECT_NE(scalar.result.stdout_text.find("SL c=23 d=23 oob=xxxx1100 unk=xxxxxxxx asc=a "
                                           "cat=deadcafebabebeef"),
            std::string::npos)
      << scalar.result.stdout_text;
  EXPECT_NE(scalar.result.stdout_text.find(
                "CAST se=fff2 ue=00f2 c2=a500 wsum=babe12340100 wm=a5 ts=a1 echo=a1"),
            std::string::npos)
      << scalar.result.stdout_text;
  EXPECT_NE(scalar.result.stdout_text.find("T4 d=12 unk=34 wm=3c"), std::string::npos)
      << scalar.result.stdout_text;
}

// =============================================================================
// 5. Per-Signal Procedural Force + Runtime External Slice-Force Overlay Blending
// =============================================================================

TEST(SvppFastpath4sSliceTest, PerSignalProceduralForceAndRuntimeExternalSliceForce) {
  const std::string sv = R"(
module top;
  // Unrelated procedurally forced signal (must NOT kill fast paths on other cones!).
  logic [7:0] forced_sig = 8'h11;
  logic [7:0] forced_obs;

  // Independent 2-state <=32b fast-path cone with intra-block blocking write -> read.
  bit [15:0] in2 = 16'h1234;
  bit [15:0] mid2;
  bit [15:0] out2;

  // Independent 4-state 48-bit fast-path cone with intra-block blocking write -> read.
  logic [47:0] in4 = 48'h1122_3344_5566;
  logic [47:0] mid4;
  logic [47:0] out4;

  always_comb begin
    forced_obs = forced_sig + 8'h01;
  end

  always_comb begin
    mid2 = in2 ^ 16'h0F0F;
    out2 = mid2 + 16'h0001;
  end

  always_comb begin
    mid4 = in4 ^ 48'h0000_FFFF_0000;
    out4 = mid4 + 48'h0000_0000_0001;
  end

  initial begin
    #5 force forced_sig = 8'hAA;
    #5 in2 = 16'h5678; in4 = 48'hAABB_CCDD_EEFF;
    #5 release forced_sig;
    #5 in2 = 16'h00FF; in4 = 48'h0011_2233_4455;
    #5;
  end
endmodule
)";

  auto design = CompileString("fp_force_guard.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  EXPECT_TRUE(plan.design_has_procedural_force);
  const auto forced_sid = design->FindSignal("top.forced_sig");
  const auto mid2_sid = design->FindSignal("top.mid2");
  const auto out2_sid = design->FindSignal("top.out2");
  const auto mid4_sid = design->FindSignal("top.mid4");
  const auto out4_sid = design->FindSignal("top.out4");
  const auto forced_obs_sid = design->FindSignal("top.forced_obs");
  ASSERT_TRUE(forced_sid && mid2_sid && out2_sid && mid4_sid && out4_sid && forced_obs_sid);
  EXPECT_TRUE(plan.signal_is_forced_target[forced_sid->Index()]);
  EXPECT_FALSE(plan.signal_is_forced_target[mid2_sid->Index()]);
  EXPECT_FALSE(plan.signal_is_forced_target[mid4_sid->Index()]);

  int elig_2s = 0;
  int elig_4s = 0;
  for (size_t i = 0; i < design->processes.size(); ++i) {
    if (plan.two_state_cone_eligible[i]) {
      ++elig_2s;
    }
    if (plan.four_state_narrow_cone_eligible[i]) {
      ++elig_4s;
    }
  }
  EXPECT_EQ(elig_2s, 1) << "2-state cone must remain fast-path eligible despite unrelated force";
  EXPECT_EQ(elig_4s, 1) << "4-state cone must remain fast-path eligible despite unrelated force";

  // Step through simulation applying runtime ExternalForceSlice on BOTH mid2 (bits [4..11])
  // and mid4 (bits [28..35] straddling the 32-bit word boundary!) to verify intra-block
  // `sig_overlay` force-blending in both 2-state and 4-state fast paths.
  for (BackendKind bk : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    RunOptions opts;
    opts.backend = bk;
    opts.threads = (bk == BackendKind::kCpuParallel) ? 4u : 1u;
    Kernel k(*design, opts);

    ASSERT_TRUE(k.RunUntil(2).has_value());
    EXPECT_EQ(k.State().ReadEffective(*forced_obs_sid).value().ToU64().value(), 0x12u);
    EXPECT_EQ(k.State().ReadEffective(*out2_sid).value().ToU64().value(), (0x1234u ^ 0x0F0Fu) + 1u);
    EXPECT_EQ(k.State().ReadEffective(*out4_sid).value().ToU64().value(),
              (0x1122'3344'5566ULL ^ 0x0000'FFFF'0000ULL) + 1ULL);

    // Apply partial-slice external force on mid2[11:4] = 8'h99 and mid4[35:28] = 8'h5A!
    ASSERT_TRUE(
        k.ExternalForceSlice(*mid2_sid, 4u, 8u, Logic4::FromU64(8u, 0x99u, false)).has_value());
    ASSERT_TRUE(
        k.ExternalForceSlice(*mid4_sid, 28u, 8u, Logic4::FromU64(8u, 0x5Au, false)).has_value());

    // Advance past t=5 (procedural force on forced_sig) and t=10 (new in2/in4!).
    // When in2/in4 change at t=10, the fast-path always_comb executes:
    //   mid2 = 0x5678 ^ 0x0F0F = 0x5977, blended with force [11:4]=0x99 => 0x5997 -> out2 = 0x5998!
    //   mid4 = 0xAABB_CCDD_EEFF ^ 0x0000_FFFF_0000 = 0xAABB_3322_EEFF,
    //          blended with force [35:28]=0x5A => 0xAAB5_A322_EEFF -> out4 = 0xAAB5_A322_EF00!
    ASSERT_TRUE(k.RunUntil(12).has_value());
    EXPECT_GT(k.FastPathEvalCount(), 0u);
    EXPECT_EQ(k.State().ReadEffective(*forced_obs_sid).value().ToU64().value(), 0xABu);
    EXPECT_EQ(k.State().ReadEffective(*mid2_sid).value().ToU64().value(), 0x5997u);
    EXPECT_EQ(k.State().ReadEffective(*out2_sid).value().ToU64().value(), 0x5998u);
    EXPECT_EQ(k.State().ReadEffective(*mid4_sid).value().ToU64().value(), 0xAAB5'A322'EEFFULL);
    EXPECT_EQ(k.State().ReadEffective(*out4_sid).value().ToU64().value(), 0xAAB5'A322'EF00ULL);

    // Release partial-slice forces at t=12: driven values must re-emerge immediately!
    ASSERT_TRUE(k.ExternalReleaseSlice(*mid2_sid, 4u, 8u).has_value());
    ASSERT_TRUE(k.ExternalReleaseSlice(*mid4_sid, 28u, 8u).has_value());
    ASSERT_TRUE(k.RunUntil(13).has_value());
    EXPECT_EQ(k.State().ReadEffective(*mid2_sid).value().ToU64().value(), 0x5977u);
    EXPECT_EQ(k.State().ReadEffective(*mid4_sid).value().ToU64().value(), 0xAABB'3322'EEFFULL);

    // Advance past t=15 (release forced_sig) and t=20 (new in2/in4 unforced).
    ASSERT_TRUE(k.RunUntil(25).has_value());
    EXPECT_EQ(k.State().ReadEffective(*out2_sid).value().ToU64().value(), (0x00FFu ^ 0x0F0Fu) + 1u);
    EXPECT_EQ(k.State().ReadEffective(*out4_sid).value().ToU64().value(),
              (0x0011'2233'4455ULL ^ 0x0000'FFFF'0000ULL) + 1ULL);
  }
}

// =============================================================================
// 6. X-Prop Mode & `unique`/`priority` Qualifier Bypass Parity
// =============================================================================

TEST(SvppFastpath4sSliceTest, XPropAndQualifierBypassParity) {
  const std::string sv = R"(
module top;
  logic       cond = 1'bx;
  logic [7:0] y_if, y_qual;
  logic [1:0] qsel = 2'b11;

  always_comb begin
    if (cond) begin
      y_if = 8'b1010_0101;
    end else begin
      y_if = 8'b1010_1010;
    end
  end

  always_comb begin
    unique if (qsel[0]) begin
      y_qual = 8'h11;
    end else if (qsel[1]) begin
      y_qual = 8'h22;
    end
  end

  initial begin
    #2;
    $display("YIF=%b YQ=%02h", y_if, y_qual);
    $finish;
  end
endmodule
)";

  auto design = CompileString("fp4s_xprop_qual.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  int fp4s_elig = 0;
  for (bool b : plan.four_state_narrow_cone_eligible) {
    if (b) {
      ++fp4s_elig;
    }
  }
  // Only the unqualified `always_comb` is eligible; `unique if` must be excluded.
  EXPECT_EQ(fp4s_elig, 1);

  // Under XPropMode::kTMerge, TryEvalFourStateFastPathProcess MUST bypass so T-merge executes!
  const RunSnapshot tmerge_s = RunDesign(*design, BackendKind::kCpuScalar, 1u, XPropMode::kTMerge);
  const RunSnapshot tmerge_p =
      RunDesign(*design, BackendKind::kCpuParallel, 4u, XPropMode::kTMerge);
  EXPECT_EQ(tmerge_s.fastpath_evals, 0u);
  EXPECT_EQ(tmerge_s.result.stdout_text, tmerge_p.result.stdout_text);
  EXPECT_NE(tmerge_s.result.stdout_text.find("YIF=1010xxxx YQ=11"), std::string::npos)
      << tmerge_s.result.stdout_text;
  EXPECT_NE(tmerge_s.result.stdout_text.find("Warning: unique if overlap violation"),
            std::string::npos)
      << tmerge_s.result.stdout_text;

  // Under XPropMode::kXMerge, result must be all-X.
  const RunSnapshot xmerge_s = RunDesign(*design, BackendKind::kCpuScalar, 1u, XPropMode::kXMerge);
  EXPECT_EQ(xmerge_s.fastpath_evals, 0u);
  EXPECT_NE(xmerge_s.result.stdout_text.find("YIF=xxxxxxxx YQ=11"), std::string::npos)
      << xmerge_s.result.stdout_text;
}

// =============================================================================
// 7. Word-Wise Slice Ops Boundary & Randomized Bit-by-Bit Oracle Parity
// =============================================================================

Logic4 RefExtractClippedSlice(const Logic4& base, int64_t lsb, uint32_t width, int64_t clip_lo,
                              int64_t clip_hi, bool result_signed) {
  Logic4 out = Logic4::AllX(width, result_signed);
  const int64_t bw = static_cast<int64_t>(base.Width());
  const int64_t eff_lo = std::max<int64_t>(0, clip_lo);
  const int64_t eff_hi = (clip_hi < 0) ? bw : std::min<int64_t>(clip_hi, bw);
  if (const auto cl = svpp::sim::detail::ClipSliceWrite(lsb, width, eff_lo, eff_hi);
      cl.has_value()) {
    for (uint32_t k = 0; k < cl->write_width; ++k) {
      out.SetBit(cl->src_bit_offset + k, base.Bit(cl->dst_bit_offset + k));
    }
  }
  return out;
}

Logic4 RefApplySliceWrite(const Logic4& current, const Logic4& rhs, int64_t lsb, uint32_t width,
                          int64_t clip_lo, int64_t clip_hi) {
  Logic4 out = current;
  const int64_t out_w = static_cast<int64_t>(out.Width());
  const int64_t eff_hi = (clip_hi < 0) ? out_w : std::min<int64_t>(clip_hi, out_w);
  const auto cl = svpp::sim::detail::ClipSliceWrite(lsb, width, clip_lo, eff_hi);
  if (!cl.has_value()) {
    return out;
  }
  const Logic4 sized = rhs.Resize(width, false);
  for (uint32_t k = 0; k < cl->write_width; ++k) {
    out.SetBit(cl->dst_bit_offset + k, sized.Bit(cl->src_bit_offset + k));
  }
  return out;
}

Logic4 MakeRandomLogic4(std::mt19937_64& rng, uint32_t width, bool is_signed) {
  Logic4 out(width, is_signed);
  for (uint32_t i = 0; i < width; ++i) {
    const uint64_t r = rng() & 3u;
    out.SetBit(i, static_cast<Bit4>(r));
  }
  return out;
}

TEST(SvppFastpath4sSliceTest, WordWiseSliceOpsBoundaryAndRandomizedOracleParity) {
  using svpp::sim::detail::ApplySliceWrite;
  using svpp::sim::detail::ExtractClippedSlice;
  using svpp::sim::detail::ExtractSlice;

  std::mt19937_64 rng(0x5F3759DF'A1B2C3D4ULL);

  // Deterministic boundary matrix across widths 1..600 (1-bit, <=32b, <=512b inline, >512b heap).
  constexpr uint32_t kWidths[] = {1u,  2u,  7u,   16u,  31u,  32u,  33u,  48u,  63u,  64u,
                                  65u, 96u, 127u, 128u, 129u, 256u, 511u, 512u, 513u, 600u};
  for (uint32_t bw : kWidths) {
    const Logic4 base = MakeRandomLogic4(rng, bw, (bw & 1u) != 0u);
    const std::vector<int64_t> lsbs = {
        std::numeric_limits<int64_t>::min() / 2,
        -65,
        -32,
        -7,
        -1,
        0,
        1,
        7,
        31,
        32,
        33,
        63,
        64,
        static_cast<int64_t>(bw) - 33,
        static_cast<int64_t>(bw) - 1,
        static_cast<int64_t>(bw),
        static_cast<int64_t>(bw) + 17,
        std::numeric_limits<int64_t>::max() / 2,
    };
    const std::vector<uint32_t> slice_ws = {1u, 3u, 16u, 31u, 32u, 33u, 64u, 95u, 128u, 512u, 540u};

    for (int64_t lsb : lsbs) {
      for (uint32_t sw : slice_ws) {
        const bool sg = ((static_cast<uint64_t>(lsb) ^ sw) & 1u) != 0u;
        const Logic4 got_ext = ExtractSlice(base, lsb, sw, sg);
        const Logic4 ref_ext =
            RefExtractClippedSlice(base, lsb, sw, 0, static_cast<int64_t>(bw), sg);
        ASSERT_EQ(got_ext, ref_ext)
            << "ExtractSlice mismatch bw=" << bw << " lsb=" << lsb << " sw=" << sw;

        const int64_t clip_lo = static_cast<int64_t>(bw / 5u);
        const int64_t clip_hi = static_cast<int64_t>((bw * 4u) / 5u);
        const Logic4 got_clip = ExtractClippedSlice(base, lsb, sw, clip_lo, clip_hi, sg);
        const Logic4 ref_clip = RefExtractClippedSlice(base, lsb, sw, clip_lo, clip_hi, sg);
        ASSERT_EQ(got_clip, ref_clip)
            << "ExtractClippedSlice mismatch bw=" << bw << " lsb=" << lsb << " sw=" << sw
            << " clip=[" << clip_lo << "," << clip_hi << ")";
      }
    }
  }

  // Test ApplySliceWrite with narrow, equal, wider, and signed RHS (checking zero-fill when
  // `src_bit_offset + write_width > rhs.Width()` or `src_bit_offset >= rhs.Width()`).
  for (uint32_t bw : {1u, 16u, 32u, 33u, 64u, 128u, 512u, 580u}) {
    const Logic4 cur = MakeRandomLogic4(rng, bw, false);
    for (uint32_t rhs_w : {1u, 5u, 32u, 37u, 96u, 520u}) {
      const Logic4 rhs = MakeRandomLogic4(rng, rhs_w, true);  // signed RHS to check unsigned resize
      for (int64_t lsb : {int64_t{-10}, int64_t{-1}, int64_t{0}, int64_t{1}, int64_t{13},
                          int64_t{32}, int64_t{63}, static_cast<int64_t>(bw) - 5}) {
        for (uint32_t sw : {1u, 8u, 32u, 45u, 128u, 520u}) {
          const Logic4 got = ApplySliceWrite(cur, rhs, lsb, sw);
          const Logic4 ref = RefApplySliceWrite(cur, rhs, lsb, sw, 0, -1);
          ASSERT_EQ(got, ref) << "ApplySliceWrite mismatch bw=" << bw << " rhs_w=" << rhs_w
                              << " lsb=" << lsb << " sw=" << sw;

          const int64_t clo = static_cast<int64_t>(bw / 4u);
          const int64_t chi = static_cast<int64_t>((bw * 3u) / 4u);
          const Logic4 got_c = ApplySliceWrite(cur, rhs, lsb, sw, clo, chi);
          const Logic4 ref_c = RefApplySliceWrite(cur, rhs, lsb, sw, clo, chi);
          ASSERT_EQ(got_c, ref_c) << "ApplySliceWrite(clipped) mismatch bw=" << bw
                                  << " rhs_w=" << rhs_w << " lsb=" << lsb << " sw=" << sw;
        }
      }
    }
  }

  // 1,500 randomized parity trials across arbitrary widths [1..600].
  std::uniform_int_distribution<uint32_t> width_dist(1u, 600u);
  for (int trial = 0; trial < 1500; ++trial) {
    const uint32_t bw = width_dist(rng);
    const uint32_t sw = width_dist(rng);
    const uint32_t rw = width_dist(rng);
    std::uniform_int_distribution<int64_t> lsb_dist(-64, static_cast<int64_t>(bw) + 32);
    const int64_t lsb = lsb_dist(rng);
    std::uniform_int_distribution<int64_t> clip_dist(-16, static_cast<int64_t>(bw) + 16);
    const int64_t c0 = clip_dist(rng);
    const int64_t c1 = ((rng() & 3u) == 0u) ? -1 : clip_dist(rng);
    const bool sg = (rng() & 1u) != 0u;

    const Logic4 base = MakeRandomLogic4(rng, bw, sg);
    const Logic4 rhs = MakeRandomLogic4(rng, rw, (rng() & 1u) != 0u);

    ASSERT_EQ(ExtractSlice(base, lsb, sw, sg),
              RefExtractClippedSlice(base, lsb, sw, 0, static_cast<int64_t>(bw), sg))
        << "Random ExtractSlice failed at trial " << trial;
    ASSERT_EQ(ExtractClippedSlice(base, lsb, sw, c0, c1, sg),
              RefExtractClippedSlice(base, lsb, sw, c0, c1, sg))
        << "Random ExtractClippedSlice failed at trial " << trial;
    ASSERT_EQ(ApplySliceWrite(base, rhs, lsb, sw, c0, c1),
              RefApplySliceWrite(base, rhs, lsb, sw, c0, c1))
        << "Random ApplySliceWrite failed at trial " << trial;
  }
}

// =============================================================================
// 6. SVA action-block procedural `assign` target tracking & MSB-only 2-state X-loss
// =============================================================================

TEST(SvppFastpath4sSliceTest, SvaActionProceduralAssignMarksForcedTarget) {
  const std::string sv = R"(
module top;
  logic clk = 1'b0;
  logic [7:0] a = 8'h12;
  logic [7:0] y_sva, z_sva;
  logic [7:0] y_exp, z_exp;
  logic [7:0] unforced_w;

  always_comb begin
    y_sva = a;
    z_sva = y_sva;
  end

  always_comb begin
    y_exp = a;
    z_exp = y_exp;
  end

  always_comb begin
    unforced_w = a + 8'h01;
  end

  assert property (@(posedge clk) 1'b1)
    assign y_sva = 8'hAA;

  initial begin
    expect (@(posedge clk) 1'b1)
      assign y_exp = 8'hAA;
  end

  initial begin
    #1;
    a = 8'h14;
    #1;
    $display("T2 y=%02h z=%02h w=%02h", y_exp, z_exp, unforced_w);
    clk = 1'b1;
    #2;
    a = 8'h34;
    #2;
    $display("T6 y=%02h z=%02h w=%02h", y_exp, z_exp, unforced_w);
    $finish;
  end
endmodule
)";

  auto design = CompileString("fp4s_sva_proc_assign.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  const auto y_sva_sig = design->FindSignal("top.y_sva");
  const auto y_exp_sig = design->FindSignal("top.y_exp");
  const auto unforced_sig = design->FindSignal("top.unforced_w");
  ASSERT_TRUE(y_sva_sig.has_value());
  ASSERT_TRUE(y_exp_sig.has_value());
  ASSERT_TRUE(unforced_sig.has_value());
  EXPECT_TRUE(plan.signal_is_forced_target[y_sva_sig->Index()])
      << "SVA pass_stmt procedural `assign y_sva = ...` must mark `y_sva` in "
         "signal_is_forced_target";
  EXPECT_TRUE(plan.signal_is_forced_target[y_exp_sig->Index()]);
  EXPECT_FALSE(plan.signal_is_forced_target[unforced_sig->Index()]);

  int eligible_comb = 0;
  for (size_t i = 0; i < design->processes.size(); ++i) {
    if (design->processes[i].kind == svpp::ir::SimProcessKind::kAlwaysComb &&
        plan.four_state_narrow_cone_eligible[i]) {
      ++eligible_comb;
    }
  }
  EXPECT_EQ(eligible_comb, 1) << "Only the unforced always_comb should stay 4s-narrow-eligible";

  const RunSnapshot scalar = RunDesign(*design, BackendKind::kCpuScalar, 1u);
  const RunSnapshot parallel = RunDesign(*design, BackendKind::kCpuParallel, 4u);
  EXPECT_GT(scalar.fastpath_evals, 0u);
  EXPECT_EQ(scalar.result.stdout_text, parallel.result.stdout_text);
  ExpectSignalsMatch(*design, scalar, parallel);
  EXPECT_NE(scalar.result.stdout_text.find("T2 y=14 z=14 w=15"), std::string::npos)
      << scalar.result.stdout_text;
  EXPECT_NE(scalar.result.stdout_text.find("T6 y=aa z=aa w=35"), std::string::npos)
      << scalar.result.stdout_text;
}

TEST(SvppFastpath4sSliceTest, NarrowingFourStateToTwoStateMsbOnlyXLossWarning) {
  const std::string sv = R"(
module top;
  logic [7:0] src = 8'bxxxx_1010;
  bit   [3:0] dst;

  assign dst = src;

  initial begin
    #2;
    $display("DST=%b", dst);
    $finish;
  end
endmodule
)";

  auto design = CompileString("fp4s_narrow_msb_xloss.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  bool found_4s_cont = false;
  for (size_t i = 0; i < design->processes.size(); ++i) {
    if (design->processes[i].kind == svpp::ir::SimProcessKind::kContinuousAssign &&
        plan.four_state_narrow_cone_eligible[i]) {
      found_4s_cont = true;
    }
  }
  EXPECT_TRUE(found_4s_cont) << "Continuous assign `dst = src` must use 4-state narrow fast path";

  const RunSnapshot scalar = RunDesign(*design, BackendKind::kCpuScalar, 1u, XPropMode::kOff, true);
  const RunSnapshot parallel =
      RunDesign(*design, BackendKind::kCpuParallel, 4u, XPropMode::kOff, true);
  EXPECT_GT(scalar.fastpath_evals, 0u);
  EXPECT_GT(scalar.result.xprop_2state_losses, 0u)
      << "Truncated MSB X/Z in 4-state->2-state narrowing assign must fire WarnTwoStateXLoss";
  EXPECT_EQ(scalar.result.xprop_2state_losses, parallel.result.xprop_2state_losses);
  EXPECT_NE(scalar.result.stdout_text.find("DST=1010"), std::string::npos)
      << scalar.result.stdout_text;
}

}  // namespace
