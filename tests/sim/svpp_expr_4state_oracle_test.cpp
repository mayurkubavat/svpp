#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include "../../libs/svpp_sim/src/kernel_ops_internal.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

std::string ReadFixtureFile(const char* filename) {
  const std::filesystem::path p = std::filesystem::path(SVPP_EXPR_4STATE_DIR) / filename;
  std::ifstream ifs(p);
  EXPECT_TRUE(ifs.is_open()) << "failed to open fixture: " << p.string();
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

void ExpectScalarAndParallelMatch(const std::string& label, const std::string& src,
                                  const std::string& expected_stdout) {
  auto design = svpp::frontend::CompileString(label, src);
  ASSERT_TRUE(design.has_value()) << label << ": " << design.error().Format();

  svpp::sim::RunOptions scalar_opts;
  scalar_opts.backend = svpp::sim::BackendKind::kCpuScalar;
  svpp::sim::Kernel scalar_kernel(*design, scalar_opts);
  const auto scalar_res = scalar_kernel.Run();
  ASSERT_TRUE(scalar_res.has_value()) << label << " (scalar): " << scalar_res.error().Format();
  EXPECT_EQ(scalar_res->stdout_text, expected_stdout) << label << " (scalar)";

  svpp::sim::RunOptions parallel_opts;
  parallel_opts.backend = svpp::sim::BackendKind::kCpuParallel;
  parallel_opts.threads = 4;
  svpp::sim::Kernel parallel_kernel(*design, parallel_opts);
  const auto parallel_res = parallel_kernel.Run();
  ASSERT_TRUE(parallel_res.has_value())
      << label << " (parallel): " << parallel_res.error().Format();
  EXPECT_EQ(parallel_res->stdout_text, scalar_res->stdout_text)
      << label << " (scalar vs parallel determinism)";
}

TEST(SvppExpr4StateOracleTest, Fixture01WidthSignednessArith) {
  ExpectScalarAndParallelMatch("01_width_signedness_arith.sv",
                               ReadFixtureFile("01_width_signedness_arith.sv"),
                               "lp=09,02,09,f7,ff,0f\n"
                               "arith=09,02,2d,0d,09,f7,21,ed\n"
                               "unary=f1,01,09,f7,f0,07\n"
                               "divmod=fd,ff,7c,01\n"
                               "fill=00000000,11111111\n");
}

TEST(SvppExpr4StateOracleTest, Fixture02ShiftsCastsRepl) {
  ExpectScalarAndParallelMatch("02_shifts_casts_repl.sv",
                               ReadFixtureFile("02_shifts_casts_repl.sv"),
                               "sh=fc,0c,7c,04,04,28,08,00\n"
                               "cast=fa,08,fa,08,10,0b\n"
                               "repl=a5,00\n"
                               "pow=1000,1000,20\n"
                               "pow_neg=0,f,1,1,0,f,1\n");
}

TEST(SvppExpr4StateOracleTest, Fixture03RelationalTernary2State) {
  ExpectScalarAndParallelMatch("03_relational_ternary_2state.sv",
                               ReadFixtureFile("03_relational_ternary_2state.sv"),
                               "rel_ss=1100\n"
                               "rel_su=0011\n"
                               "rel_uu=0011\n"
                               "rel_w=0111\n"
                               "eq_w=1011\n"
                               "tern=ff,0f,10,0f\n");
}

TEST(SvppExpr4StateOracleTest, Fixture04Arith4StateXZ) {
  ExpectScalarAndParallelMatch("04_arith_4state_xz.sv", ReadFixtureFile("04_arith_4state_xz.sv"),
                               "add_x=xxxxxxxx sub_x=xxxxxxxx mul_x=xxxxxxxx\n"
                               "div_x=xxxxxxxx mod_x=xxxxxxxx umin_x=xxxxxxxx\n"
                               "add_z=xxxxxxxx mul_z=xxxxxxxx\n"
                               "div0=xxxxxxxx mod0=xxxxxxxx sdiv0=xxxxxxxx smod0=xxxxxxxx\n"
                               "sh_data=x1z01000,0010x1z0,xxx1,zzz1\n"
                               "sh_amt=xxxxxxxx,xxxxxxxx,xxxxxxxx,xxxxxxxx\n");
}

TEST(SvppExpr4StateOracleTest, Fixture05BitwiseReduction4State) {
  ExpectScalarAndParallelMatch("05_bitwise_reduction_4state.sv",
                               ReadFixtureFile("05_bitwise_reduction_4state.sv"),
                               "not_0=x\n"
                               "bw_0_0=xxxx\n"
                               "bw_0_1=xxxx\n"
                               "bw_0_2=x1xx\n"
                               "bw_0_3=0xxx\n"
                               "not_1=x\n"
                               "bw_1_0=xxxx\n"
                               "bw_1_1=xxxx\n"
                               "bw_1_2=x1xx\n"
                               "bw_1_3=0xxx\n"
                               "not_2=0\n"
                               "bw_2_0=x1xx\n"
                               "bw_2_1=x1xx\n"
                               "bw_2_2=1101\n"
                               "bw_2_3=0110\n"
                               "not_3=1\n"
                               "bw_3_0=0xxx\n"
                               "bw_3_1=0xxx\n"
                               "bw_3_2=0110\n"
                               "bw_3_3=0001\n"
                               "vec=00xx,11xx,11xx,10xx\n"
                               "red0=0110xx\n"
                               "red1=xxxxxx\n"
                               "red2=100101\n"
                               "log1=00x11x\n"
                               "log2=10xx0x\n"
                               "log3=1x1x\n");
}

TEST(SvppExpr4StateOracleTest, Fixture06Equality4State) {
  ExpectScalarAndParallelMatch("06_equality_4state.sv", ReadFixtureFile("06_equality_4state.sv"),
                               "leq=10xx01\n"
                               "leq_z=xxxx\n"
                               "ceq=101110\n"
                               "ceq_sext=1100\n"
                               "weq=101x0x\n"
                               "rel_xz=xxxxxx\n");
}

TEST(SvppExpr4StateOracleTest, Fixture07TernaryControl4State) {
  ExpectScalarAndParallelMatch("07_ternary_control_4state.sv",
                               ReadFixtureFile("07_ternary_control_4state.sv"),
                               "tern_x=1xx001xx\n"
                               "tern_z=1x1x0x0x\n"
                               "tern_mb=a5,a5,1010xxxx,0011xxxx\n"
                               "tern_promo=11111010,xxxx1010\n"
                               "if_x=else\n"
                               "if_z=else\n"
                               "if_0x=else\n"
                               "if_0z=else\n"
                               "if_1x=then\n"
                               "if_1z=then\n"
                               "while_cnt=0\n");
}

TEST(SvppExpr4StateOracleTest, Fixture08Case4State) {
  ExpectScalarAndParallelMatch("08_case_4state.sv", ReadFixtureFile("08_case_4state.sv"),
                               "c1=exact_xz\n"
                               "cz1=pat_q\n"
                               "cz2=def_x_nomatch\n"
                               "cz3=sel_z_wild\n"
                               "cx1=sel_x_wild\n"
                               "cx2=pat_xz_wild\n"
                               "cx3=sel_z_wild\n"
                               "cctx=10\n"
                               "csgn=match_neg1\n");
}

TEST(SvppExpr4StateOracleTest, Fixture09SelectOob4State) {
  ExpectScalarAndParallelMatch("09_select_oob_4state.sv",
                               ReadFixtureFile("09_select_oob_4state.sv"),
                               "b0=0\n"
                               "b7=1\n"
                               "b_neg=x\n"
                               "b_hi=x\n"
                               "b_x=x\n"
                               "b_z=x\n"
                               "c_hi_oob=xx10\n"
                               "c_lo_oob=00xx\n"
                               "c_all_oob=xxxx\n"
                               "p_in=1011\n"
                               "p_hi=xx10\n"
                               "m_lo=00xx\n"
                               "p_x=xxxx\n"
                               "hi_v=1,0,x,01\n"
                               "asc_v=1,0,x,1100\n"
                               "shadow=5c\n"
                               "arr_oob=xxxxxxxx\n"
                               "arr_neg=xxxxxxxx\n"
                               "arr_x=xxxxxxxx\n");
}

TEST(SvppExpr4StateOracleTest, Fixture10TwoStateFourStateConv) {
  ExpectScalarAndParallelMatch("10_two_state_four_state_conv.sv",
                               ReadFixtureFile("10_two_state_four_state_conv.sv"),
                               "def=xxxxxxxx,00000000,00000000,xxxxxxxx\n"
                               "4to2=10010100,94,00000094\n"
                               "s4to2_xmsb=00000005\n"
                               "s4to2_1msb=fffffff8\n"
                               "2to4=0a,fffffffb\n"
                               "mix_expr=xxxxxxxx\n"
                               "cast2=00000008,84\n");
}

TEST(SvppExpr4StateOracleTest, Fixture11Inside2State) {
  ExpectScalarAndParallelMatch("11_inside_2state.sv", ReadFixtureFile("11_inside_2state.sv"),
                               "in=1,1,0,1\n"
                               "ci1=mid\n"
                               "ci2=wild\n"
                               "ci3=def\n");
}

TEST(SvppExpr4StateOracleTest, Fixture12IeeeStrict4State) {
  ExpectScalarAndParallelMatch("12_ieee_strict_4state.sv",
                               ReadFixtureFile("12_ieee_strict_4state.sv"),
                               "tern_zz=01xx\n"
                               "inside=1,1,0,1,x,0\n"
                               "ci2=wild\n"
                               "ci3=def_x_nomatch\n"
                               "arr_oob_ieee=PASS\n"
                               "u64_negpow=PASS\n");
}

TEST(SvppExpr4StateOracleTest, Fixture13WideAndFunc4State) {
  ExpectScalarAndParallelMatch("13_wide_and_func_4state.sv",
                               ReadFixtureFile("13_wide_and_func_4state.sv"),
                               "cont=0a\n"
                               "wadd=000000010000000000000000\n"
                               "wsh=0000ffffffff00000000aaaa\n"
                               "wtern=aaaa5555xxxxxxxx12345678\n"
                               "fcz=8,0,4\n"
                               "fcx=a,5\n"
                               "lslice=11111000\n");
}

TEST(SvppExpr4StateOracleTest, Fixture14OperatorPrecedence) {
  // Each row checks the implicit parse, its IEEE grouping and a different explicit grouping.
  // Fixed expected values catch shared parser or evaluation bugs even when both backends agree.
  ExpectScalarAndParallelMatch("14_operator_precedence.sv",
                               ReadFixtureFile("14_operator_precedence.sv"),
                               "unary-power=4,4,-4\n"
                               "power-chain=64,64,512\n"
                               "mul-power=18,18,36\n"
                               "div-mul=12,12,3\n"
                               "add-mul=8,8,10\n"
                               "sub-chain=5,5,11\n"
                               "shift-add=8,8,4\n"
                               "shift-lt=0,0,2\n"
                               "eq-lt=0,0,1\n"
                               "and-eq=0,0,1\n"
                               "and-wild=0,0,1\n"
                               "xor-and=3,3,2\n"
                               "or-xor=1,1,0\n"
                               "bit-or-log-and=0,0,1\n"
                               "log-or-and=1,1,0\n"
                               "or-choice=4,4,1\n"
                               "choice-chain=0,0,3\n"
                               "implies-choice=1,1,0\n"
                               "implies-chain=1,1,0\n"
                               "implies-iff=1,1,0\n"
                               "folded=64,4,8,0,0,1,1,0\n");
}

TEST(SvppExpr4StateOracleTest, InsidePrecedenceAndConditionalBeforeImplication) {
  // IEEE 1800-2023 Table 11-2. Icarus 13 lacks inside, and insim 0.1.0 binds the
  // trailing implication to the false arm. Check these directly against the standard.
  constexpr const char* kSrc = R"sv(
    module top;
      initial begin
        // Addition binds first. A relational operator and inside have equal precedence.
        $display("add-inside=%0d,%0d,%0d", 2 + 2 inside {4},
                 (2 + 2) inside {4}, 2 + (2 inside {4}));
        $display("lt-inside=%0d,%0d,%0d", 1 < 2 inside {1},
                 (1 < 2) inside {1}, 1 < (2 inside {1}));
        $display("choice-implies=%0d,%0d,%0d", 1 ? 1 : 0 -> 0,
                 (1 ? 1 : 0) -> 0, 1 ? 1 : (0 -> 0));
        $finish;
      end
    endmodule
  )sv";
  ExpectScalarAndParallelMatch("inside_and_implication.sv", kSrc,
                               "add-inside=1,1,2\n"
                               "lt-inside=1,1,0\n"
                               "choice-implies=0,0,1\n");
}

TEST(SvppExpr4StateOracleTest, QuestionMarkLiteralIsHighZAndUbsanSafeEdgeCases) {
  // IEEE 1800-2023 §5.7.1: `?` in SV literals is synonymous with `z` (NOT `x`).
  const auto parsed = svpp::Logic4::ParseSvLiteral("4'b1?0?");
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->Bit(3), svpp::Bit4::kOne);
  EXPECT_EQ(parsed->Bit(2), svpp::Bit4::kZ);
  EXPECT_EQ(parsed->Bit(1), svpp::Bit4::kZero);
  EXPECT_EQ(parsed->Bit(0), svpp::Bit4::kZ);

  // Verify INT64_MIN / -1 (no UBSan overflow), negative power exponents, and `inside` in
  // `always_comb` sensitivity tracking.
  constexpr const char* kSrc = R"sv(
    module top;
      logic signed [63:0] min64, neg1, q, r;
      logic [3:0] v;
      logic hit;

      always_comb begin
        hit = (v inside {4'b1?0?, [4'd2:4'd5]});
      end

      initial begin
        min64 = 64'sh8000_0000_0000_0000;
        neg1  = -64'sd1;
        q = min64 / neg1;
        r = min64 % neg1;
        $display("div64=%h,%h", q, r);
        $display("negpow=%0d,%0d,%0d,%b",
                 (-32'sd1 ** -32'sd2),
                 (-32'sd1 ** -32'sd3),
                 (32'sd2 ** -32'sd3),
                 (32'sd0 ** -32'sd1));
        v = 4'd0; #1; $display("h0=%b", hit);
        v = 4'd4; #1; $display("h1=%b", hit);
        v = 4'b1001; #1; $display("h2=%b", hit);
        $finish;
      end
    endmodule
  )sv";

  ExpectScalarAndParallelMatch("ubsan_and_comb_inside.sv", kSrc,
                               "div64=8000000000000000,0000000000000000\n"
                               "negpow=1,-1,0,xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\n"
                               "h0=0\n"
                               "h1=1\n"
                               "h2=1\n");
}

svpp::Logic4 MakeDetLogic4(uint32_t width, bool is_signed, uint64_t seed, bool allow_xz) {
  svpp::Logic4 out(width, is_signed);
  uint64_t s = seed ^ (static_cast<uint64_t>(width) * 0x9E3779B97F4A7C15ULL);
  for (uint32_t i = 0u; i < width; ++i) {
    s ^= s >> 12u;
    s ^= s << 25u;
    s ^= s >> 27u;
    const uint64_t r = s * 0x2545F4914F6CDD1DULL;
    const uint32_t code = allow_xz ? static_cast<uint32_t>((r >> 58u) & 3u)
                                   : static_cast<uint32_t>((r >> 58u) & 1u);
    out.SetBit(i, static_cast<svpp::Bit4>(code));
  }
  return out;
}

void ExpectLogic4ExactEq(const svpp::Logic4& actual, const svpp::Logic4& expected,
                         const char* ctx) {
  EXPECT_EQ(actual.Width(), expected.Width()) << ctx;
  EXPECT_EQ(actual.IsSigned(), expected.IsSigned()) << ctx;
  EXPECT_EQ(actual, expected) << ctx << " actual=" << actual.FormatCompactSv()
                              << " expected=" << expected.FormatCompactSv();
}

svpp::Logic4 RefClippedSlice(const svpp::StateBuffer& sb, svpp::SignalId id, int64_t phys_lsb,
                             uint32_t width, int64_t clip_lo, int64_t clip_hi, bool result_signed,
                             bool four_state) {
  const uint32_t w = (width == 0u) ? 1u : width;
  const int64_t sig_w = static_cast<int64_t>(sb.SignalLayouts()[id.Index()].width);
  const int64_t eff_lo = std::max<int64_t>(0, clip_lo);
  const int64_t eff_hi = std::max<int64_t>(0, std::min<int64_t>(clip_hi, sig_w));
  svpp::Logic4 out = four_state ? svpp::Logic4::AllX(w, result_signed)
                                : svpp::Logic4::Zero(w, result_signed);
  if (width == 0u || eff_lo >= eff_hi) return out;
  for (uint32_t i = 0u; i < width; ++i) {
    if (phys_lsb > std::numeric_limits<int64_t>::max() - static_cast<int64_t>(i)) continue;
    const int64_t idx = phys_lsb + static_cast<int64_t>(i);
    if (idx >= eff_lo && idx < eff_hi) {
      out.SetBit(i, sb.ReadEffectiveBit(id, idx));
    }
  }
  return out;
}

TEST(SvppExpr4StateOracleTest, StateBufferSliceDirectDifferential) {
  using namespace svpp;
  StateBuffer sb;
  EXPECT_FALSE(sb.ReadEffectiveSlice(SignalId::Invalid(), 0, 8, false, true).has_value());
  EXPECT_FALSE(sb.ReadEffectiveClippedSlice(SignalId(99u), 0, 8, 0, 8, false, true).has_value());

  constexpr std::array<uint32_t, 9> kSigWidths = {1u, 7u, 32u, 33u, 64u, 65u, 128u, 256u, 1024u};
  constexpr std::array<uint32_t, 12> kSliceWidths = {
      1u, 5u, 17u, 31u, 32u, 33u, 63u, 64u, 65u, 127u, 256u, 513u};

  for (size_t si = 0u; si < kSigWidths.size(); ++si) {
    const uint32_t sw = kSigWidths[si];
    const SignalId id =
        sb.AddSignal(sw, (si & 1u) != 0u, true, MakeDetLogic4(sw, false, 0x100u + si, true));
    ASSERT_TRUE(id.IsValid());

    // Zero width & negative clip_hi (must never act as unbounded).
    const auto z4 = sb.ReadEffectiveClippedSlice(id, 0, 0u, 0, static_cast<int64_t>(sw), false, true);
    ASSERT_TRUE(z4.has_value());
    ExpectLogic4ExactEq(*z4, Logic4::AllX(1u, false), "width0_4s");
    const auto z2 = sb.ReadEffectiveClippedSlice(id, 0, 0u, 0, static_cast<int64_t>(sw), true, false);
    ASSERT_TRUE(z2.has_value());
    ExpectLogic4ExactEq(*z2, Logic4::Zero(1u, true), "width0_2s");
    for (int64_t neg_hi : {int64_t{-1}, int64_t{-64}, std::numeric_limits<int64_t>::min()}) {
      const auto r4 = sb.ReadEffectiveClippedSlice(id, 0, 8u, 0, neg_hi, false, true);
      ASSERT_TRUE(r4.has_value());
      ExpectLogic4ExactEq(*r4, Logic4::AllX(8u, false), "neg_clip_hi_4s");
      const auto r2 = sb.ReadEffectiveClippedSlice(id, 0, 8u, 0, neg_hi, false, false);
      ASSERT_TRUE(r2.has_value());
      ExpectLogic4ExactEq(*r2, Logic4::Zero(8u, false), "neg_clip_hi_2s");
    }

    auto verify_all_slices = [&](const char* phase) {
      const std::array<int64_t, 12> lsbs = {
          std::numeric_limits<int64_t>::min(), -17, -1, 0, 1, 7, 31, 32, 33, 63,
          static_cast<int64_t>(sw) - 5, static_cast<int64_t>(sw) + 3};
      for (uint32_t w : kSliceWidths) {
        for (int64_t lsb : lsbs) {
          for (bool f4 : {true, false}) {
            const bool sg = ((w + static_cast<uint32_t>(lsb & 7)) & 1u) != 0u;
            const auto got = sb.ReadEffectiveSlice(id, lsb, w, sg, f4);
            ASSERT_TRUE(got.has_value()) << phase;
            ExpectLogic4ExactEq(*got, RefClippedSlice(sb, id, lsb, w, 0, static_cast<int64_t>(sw), sg, f4), phase);
            const int64_t clo = (sw > 12u) ? 5 : 0;
            const int64_t chi = (sw > 12u) ? (static_cast<int64_t>(sw) - 4) : static_cast<int64_t>(sw);
            const auto got_c = sb.ReadEffectiveClippedSlice(id, lsb, w, clo, chi, sg, f4);
            ASSERT_TRUE(got_c.has_value()) << phase;
            ExpectLogic4ExactEq(*got_c, RefClippedSlice(sb, id, lsb, w, clo, chi, sg, f4), phase);
          }
        }
      }
      // Unchecked 1..64-bit fast path including 3-word-spanning reads (e.g. lsb=31, w=64).
      for (uint32_t w : {1u, 7u, 31u, 32u, 33u, 63u, 64u}) {
        if (w > sw) continue;
        for (uint32_t lsb : {0u, 1u, 15u, 31u, 32u, 33u, 63u, sw - w}) {
          if (lsb + w > sw) continue;
          const auto [got_v, got_x] = sb.ReadEffectiveSlice64Unchecked(id, lsb, w);
          const Logic4 ref = RefClippedSlice(sb, id, static_cast<int64_t>(lsb), w, 0, static_cast<int64_t>(sw), false, true);
          uint64_t exp_v = static_cast<uint64_t>(ref.ValWord(0u));
          uint64_t exp_x = static_cast<uint64_t>(ref.XzWord(0u));
          if (w > 32u) {
            exp_v |= static_cast<uint64_t>(ref.ValWord(1u)) << 32u;
            exp_x |= static_cast<uint64_t>(ref.XzWord(1u)) << 32u;
          }
          EXPECT_EQ(got_v, exp_v) << phase << " sw=" << sw << " lsb=" << lsb << " w=" << w;
          EXPECT_EQ(got_x, exp_x) << phase << " sw=" << sw << " lsb=" << lsb << " w=" << w;
        }
      }
    };

    verify_all_slices("unforced");
    // Apply partial cross-word force slice and re-verify every slice tier.
    const uint32_t flsb = (sw > 40u) ? 29u : 0u;
    const uint32_t fw = std::min<uint32_t>(sw - flsb, 37u);
    ASSERT_TRUE(sb.ForceSlice(id, flsb, fw, MakeDetLogic4(fw, false, 0x999u + si, true)).has_value());
    verify_all_slices("partial_forced");
    ASSERT_TRUE(sb.Release(id).has_value());
  }
}

TEST(SvppExpr4StateOracleTest, ConcatAndReplicateDifferential) {
  using namespace svpp;
  using namespace svpp::sim::detail;

  auto ref_concat = [](std::span<const Logic4* const> parts, uint32_t total_bits) {
    if (total_bits == 0u) return Logic4::Zero(1u, false);
    Logic4 out(total_bits, false);
    uint32_t cur = total_bits;
    for (const Logic4* p : parts) {
      cur -= p->Width();
      for (uint32_t b = 0u; b < p->Width(); ++b) out.SetBit(cur + b, p->Bit(b));
    }
    return out;
  };
  auto ref_rep = [&](std::span<const Logic4* const> parts, uint32_t unit_bits, uint32_t rep_count) {
    if (rep_count == 0u || unit_bits == 0u) return Logic4::Zero(1u, false);
    const Logic4 unit = ref_concat(parts, unit_bits);
    Logic4 out(unit_bits * rep_count, false);
    for (uint32_t r = 0u; r < rep_count; ++r) {
      for (uint32_t b = 0u; b < unit_bits; ++b) out.SetBit(r * unit_bits + b, unit.Bit(b));
    }
    return out;
  };

  ExpectLogic4ExactEq(ConcatLogic4({}, 0u), Logic4::Zero(1u, false), "concat_empty");
  ExpectLogic4ExactEq(ReplicateLogic4({}, 0u, 5u), Logic4::Zero(1u, false), "rep_unit0");

  // Multi-part concats spanning <=32b, 33..64b, 65..512b, and >512b (up to 1024b).
  const std::vector<std::vector<uint32_t>> concat_cases = {
      {1u}, {7u, 5u, 3u}, {17u, 15u}, {32u}, {1u, 31u, 1u}, {33u, 31u}, {64u},
      {13u, 27u, 25u}, {32u, 32u, 32u}, {1u, 63u, 65u, 3u}, {129u, 257u, 127u},
      {31u, 64u, 128u, 256u, 545u}};
  for (size_t ci = 0u; ci < concat_cases.size(); ++ci) {
    std::vector<Logic4> owned;
    std::vector<const Logic4*> ptrs;
    uint32_t total = 0u;
    for (size_t pi = 0u; pi < concat_cases[ci].size(); ++pi) {
      const uint32_t w = concat_cases[ci][pi];
      owned.push_back(MakeDetLogic4(w, (pi & 1u) != 0u, 0x200u + ci * 31u + pi, true));
      total += w;
    }
    for (const Logic4& v : owned) ptrs.push_back(&v);
    ExpectLogic4ExactEq(ConcatLogic4(ptrs, total), ref_concat(ptrs, total), "concat_diff");
  }

  // 1-bit splats for all 4 Bit4 values across all width tiers.
  for (Bit4 b : {Bit4::kZero, Bit4::kOne, Bit4::kX, Bit4::kZ}) {
    const Logic4 one = Bit1(b);
    const std::array<const Logic4*, 1> ptrs = {&one};
    for (uint32_t rc : {0u, 1u, 2u, 7u, 31u, 32u, 33u, 63u, 64u, 65u, 128u, 513u, 1024u}) {
      ExpectLogic4ExactEq(ReplicateLogic4(ptrs, 1u, rc), ref_rep(ptrs, 1u, rc), "rep_1bit");
    }
  }

  // Multi-bit & multi-part replications across odd/aligned widths and all tiers.
  const std::vector<std::vector<uint32_t>> rep_units = {
      {2u}, {3u}, {5u}, {3u, 4u}, {13u}, {11u, 10u}, {31u}, {32u}, {17u, 16u}, {65u}};
  constexpr std::array<uint32_t, 7> kRepCounts = {0u, 1u, 2u, 3u, 7u, 64u, 129u};
  for (size_t ui = 0u; ui < rep_units.size(); ++ui) {
    std::vector<Logic4> owned;
    std::vector<const Logic4*> ptrs;
    uint32_t uw = 0u;
    for (size_t pi = 0u; pi < rep_units[ui].size(); ++pi) {
      owned.push_back(MakeDetLogic4(rep_units[ui][pi], false, 0x500u + ui * 19u + pi, true));
      uw += rep_units[ui][pi];
    }
    for (const Logic4& v : owned) ptrs.push_back(&v);
    for (uint32_t rc : kRepCounts) {
      if (uw * rc > 2048u) continue;
      ExpectLogic4ExactEq(ReplicateLogic4(ptrs, uw, rc), ref_rep(ptrs, uw, rc), "rep_multi");
    }
  }
}

TEST(SvppExpr4StateOracleTest, WordParallelKernelOpsDifferential) {
  using namespace svpp;
  using namespace svpp::sim::detail;
  constexpr std::array<uint32_t, 12> kWidths = {
      1u, 5u, 31u, 32u, 33u, 63u, 64u, 65u, 127u, 128u, 129u, 256u};

  // Naive bit-by-bit reference oracles.
  auto ref_compare = [](const Logic4& a, const Logic4& b, bool as_signed) -> std::optional<int> {
    if (!a.IsKnown() || !b.IsKnown()) return std::nullopt;
    const uint32_t w = std::max(a.Width(), b.Width());
    const Logic4 sa = a.Resize(w, as_signed && a.IsSigned());
    const Logic4 sb = b.Resize(w, as_signed && b.IsSigned());
    if (as_signed) {
      const bool na = sa.Bit(w - 1u) == Bit4::kOne;
      const bool nb = sb.Bit(w - 1u) == Bit4::kOne;
      if (na != nb) return na ? -1 : 1;
    }
    for (uint32_t i = w; i-- > 0u;) {
      if (sa.Bit(i) != sb.Bit(i)) return (sa.Bit(i) == Bit4::kOne) ? 1 : -1;
    }
    return 0;
  };
  auto ref_eq = [](const Logic4& a, const Logic4& b, int mode, bool neg) -> Logic4 {
    const uint32_t w = std::max(a.Width(), b.Width());
    const bool sg = a.IsSigned() && b.IsSigned();
    const Logic4 sa = a.Resize(w, sg), sb = b.Resize(w, sg);
    bool unk = false;
    for (uint32_t i = 0u; i < w; ++i) {
      const Bit4 ba = sa.Bit(i), bb = sb.Bit(i);
      if (mode == 0) {  // logical ==/!=
        const bool ka = (ba == Bit4::kZero || ba == Bit4::kOne);
        const bool kb = (bb == Bit4::kZero || bb == Bit4::kOne);
        if (ka && kb) { if (ba != bb) return Bool1(neg); } else { unk = true; }
      } else if (mode == 1) {  // case ===/!==
        if (ba != bb) return Bool1(neg);
      } else if (mode == 2) {  // casez
        if (ba != Bit4::kZ && bb != Bit4::kZ && ba != bb) return Bool1(false);
      } else if (mode == 3) {  // casex
        const bool ka = (ba == Bit4::kZero || ba == Bit4::kOne);
        const bool kb = (bb == Bit4::kZero || bb == Bit4::kOne);
        if (ka && kb && ba != bb) return Bool1(false);
      } else {  // wild ==?/!=?
        if (bb == Bit4::kX || bb == Bit4::kZ) continue;
        if (ba == Bit4::kX || ba == Bit4::kZ) { unk = true; }
        else if (ba != bb) { return Bool1(neg); }
      }
    }
    return unk ? Bit1(Bit4::kX) : Bool1(!neg);
  };
  auto ref_red = [](ir::IrUnaryOp op, const Logic4& v) -> Logic4 {
    bool saw_x = false;
    uint32_t ones = 0u;
    for (uint32_t i = 0u; i < v.Width(); ++i) {
      const Bit4 b = v.Bit(i);
      if (op == ir::IrUnaryOp::kRedAnd || op == ir::IrUnaryOp::kRedNand) {
        if (b == Bit4::kZero) return Bool1(op == ir::IrUnaryOp::kRedNand);
        if (b != Bit4::kOne) saw_x = true;
      } else if (op == ir::IrUnaryOp::kRedOr || op == ir::IrUnaryOp::kRedNor) {
        if (b == Bit4::kOne) return Bool1(op == ir::IrUnaryOp::kRedOr);
        if (b != Bit4::kZero) saw_x = true;
      } else {
        if (b == Bit4::kX || b == Bit4::kZ) return Bit1(Bit4::kX);
        if (b == Bit4::kOne) ++ones;
      }
    }
    if (op == ir::IrUnaryOp::kRedAnd || op == ir::IrUnaryOp::kRedNand)
      return saw_x ? Bit1(Bit4::kX) : Bool1(op == ir::IrUnaryOp::kRedAnd);
    if (op == ir::IrUnaryOp::kRedOr || op == ir::IrUnaryOp::kRedNor)
      return saw_x ? Bit1(Bit4::kX) : Bool1(op == ir::IrUnaryOp::kRedNor);
    const bool odd = (ones & 1u) != 0u;
    return Bool1(op == ir::IrUnaryOp::kRedXor ? odd : !odd);
  };
  auto ref_matches_known = [](const Logic4& pat, int64_t val) -> bool {
    const auto uval = static_cast<uint64_t>(val);
    for (uint32_t i = 0u; i < pat.Width(); ++i) {
      const Bit4 pb = pat.Bit(i);
      if (pb == Bit4::kX || pb == Bit4::kZ) continue;
      const bool vb = (i < 64u) ? (((uval >> i) & 1ULL) != 0ULL) : (pat.IsSigned() && val < 0);
      if ((pb == Bit4::kOne) != vb) return false;
    }
    return true;
  };

  for (Bit4 b : {Bit4::kZero, Bit4::kOne, Bit4::kX, Bit4::kZ}) {
    const Logic4 got1 = Bit1(b);
    EXPECT_EQ(got1.Width(), 1u);
    EXPECT_EQ(got1.Bit(0u), b);
  }

  for (size_t wi = 0u; wi < kWidths.size(); ++wi) {
    const uint32_t w = kWidths[wi];
    // FillBits across all 4 states & signedness.
    for (Bit4 b : {Bit4::kZero, Bit4::kOne, Bit4::kX, Bit4::kZ}) {
      for (bool sg : {false, true}) {
        const Logic4 got = FillBits(w, b, sg);
        Logic4 exp(w, sg);
        for (uint32_t i = 0u; i < w; ++i) exp.SetBit(i, b);
        ExpectLogic4ExactEq(got, exp, "FillBits");
      }
    }

    // Reductions (specifically including all-ones to catch top-word mask bugs!).
    std::vector<Logic4> red_vecs = {
        FillBits(w, Bit4::kZero, false), FillBits(w, Bit4::kOne, false),
        FillBits(w, Bit4::kX, false),   FillBits(w, Bit4::kZ, false),
        MakeDetLogic4(w, false, 0x300u + wi, false), MakeDetLogic4(w, false, 0x400u + wi, true)};
    Logic4 ones_with_x = FillBits(w, Bit4::kOne, false);
    ones_with_x.SetBit(w - 1u, Bit4::kX);
    red_vecs.push_back(ones_with_x);
    Logic4 zeros_with_z = FillBits(w, Bit4::kZero, false);
    zeros_with_z.SetBit(w - 1u, Bit4::kZ);
    red_vecs.push_back(zeros_with_z);
    for (const Logic4& v : red_vecs) {
      for (ir::IrUnaryOp op : {ir::IrUnaryOp::kRedAnd, ir::IrUnaryOp::kRedNand,
                               ir::IrUnaryOp::kRedOr, ir::IrUnaryOp::kRedNor,
                               ir::IrUnaryOp::kRedXor, ir::IrUnaryOp::kRedXnor}) {
        ExpectLogic4ExactEq(EvalUnary(op, v), ref_red(op, v), "EvalUnary_red");
      }
    }

    // Arithmetic right shift (`>>>`) with MSB in {0, 1, X, Z}.
    for (Bit4 msb : {Bit4::kZero, Bit4::kOne, Bit4::kX, Bit4::kZ}) {
      Logic4 v = MakeDetLogic4(w, true, 0x600u + wi + static_cast<uint32_t>(msb), true);
      v.SetBit(w - 1u, msb);
      for (uint32_t sh : {0u, 1u, 5u, 31u, 32u, 33u, w > 1u ? w - 1u : 0u, w, w + 5u}) {
        const Logic4 got = EvalShift(v, Logic4::FromU64(32u, sh, false), ir::IrBinaryOp::kAShr);
        Logic4 exp = (sh >= w) ? FillBits(w, msb, true) : v.Shr(sh);
        if (sh > 0u && sh < w) {
          for (uint32_t i = w - sh; i < w; ++i) exp.SetBit(i, msb);
        }
        ExpectLogic4ExactEq(got, exp, "EvalShift_AShr");
      }
    }

    // Pairwise comparisons, equalities, TMerge, and MatchesKnownBits.
    const uint32_t w2 = kWidths[(wi + 3u) % kWidths.size()];
    for (bool sg_a : {false, true}) {
      for (bool sg_b : {false, true}) {
        const Logic4 ka = MakeDetLogic4(w, sg_a, 0x700u + wi, false);
        const Logic4 kb = MakeDetLogic4(w2, sg_b, 0x800u + wi, false);
        for (bool as_s : {false, true}) {
          EXPECT_EQ(CompareLogic4(ka, kb, as_s), ref_compare(ka, kb, as_s));
          EXPECT_EQ(CompareLogic4(ka, ka, as_s), ref_compare(ka, ka, as_s));
        }
        const Logic4 xa = MakeDetLogic4(w, sg_a, 0x900u + wi, true);
        const Logic4 xb = MakeDetLogic4(w2, sg_b, 0xA00u + wi, true);
        for (bool neg : {false, true}) {
          ExpectLogic4ExactEq(EvalLogicalEq(xa, xb, neg), ref_eq(xa, xb, 0, neg), "LogicalEq");
          ExpectLogic4ExactEq(EvalLogicalEq(ka, ka, neg), ref_eq(ka, ka, 0, neg), "LogicalEqEq");
          ExpectLogic4ExactEq(EvalCaseEq(xa, xb, neg), ref_eq(xa, xb, 1, neg), "CaseEq");
          ExpectLogic4ExactEq(EvalCaseEq(xa, xa, neg), ref_eq(xa, xa, 1, neg), "CaseEqSelf");
          ExpectLogic4ExactEq(EvalWildEq(xa, xb, neg), ref_eq(xa, xb, 4, neg), "WildEq");
        }
        ExpectLogic4ExactEq(EvalCaseZEq(xa, xb), ref_eq(xa, xb, 2, false), "CaseZEq");
        ExpectLogic4ExactEq(EvalCaseXEq(xa, xb), ref_eq(xa, xb, 3, false), "CaseXEq");
        ExpectLogic4ExactEq(EvalCaseZEq(xa, xa), ref_eq(xa, xa, 2, false), "CaseZEqSelf");
        ExpectLogic4ExactEq(EvalCaseXEq(xa, xa), ref_eq(xa, xa, 3, false), "CaseXEqSelf");

        // MergeTMergeLogic4 against bit-by-bit MergeTMergeBit.
        const uint32_t wm = std::max(xa.Width(), xb.Width());
        const bool sgm = xa.IsSigned() && xb.IsSigned();
        const Logic4 rxa = xa.Resize(wm, sgm), rxb = xb.Resize(wm, sgm);
        Logic4 exp_tm(wm, sgm);
        for (uint32_t b = 0u; b < wm; ++b) exp_tm.SetBit(b, MergeTMergeBit(rxa.Bit(b), rxb.Bit(b)));
        ExpectLogic4ExactEq(MergeTMergeLogic4(xa, xb), exp_tm, "MergeTMerge");
      }
    }

    // MatchesKnownBits on known/mixed patterns and edge int64 values (including width > 64).
    for (bool sg : {false, true}) {
      for (int64_t val : {int64_t{0}, int64_t{1}, int64_t{-1}, int64_t{0x123456789ABCDEF0LL},
                          std::numeric_limits<int64_t>::min(),
                          std::numeric_limits<int64_t>::max()}) {
        const Logic4 pat_rand = MakeDetLogic4(w, sg, 0xB00u + wi + static_cast<uint64_t>(val), true);
        EXPECT_EQ(MatchesKnownBits(pat_rand, val), ref_matches_known(pat_rand, val));
        Logic4 pat_match = sg ? Logic4::FromI64(w, val, true) : Logic4::FromU64(w, static_cast<uint64_t>(val), false);
        pat_match.SetBit(0u, Bit4::kX);
        if (w > 2u) pat_match.SetBit(w - 1u, Bit4::kZ);
        EXPECT_EQ(MatchesKnownBits(pat_match, val), ref_matches_known(pat_match, val));
        if (w > 2u) {
          Logic4 pat_mis = pat_match;
          pat_mis.SetBit(w - 2u, (pat_mis.Bit(w - 2u) == Bit4::kOne) ? Bit4::kZero : Bit4::kOne);
          EXPECT_FALSE(MatchesKnownBits(pat_mis, val));
        }
      }
    }
  }

  // Verify shared inline helpers: Logic4ToKnownI64, AlignOwned, AlignRef.
  EXPECT_EQ(Logic4ToKnownI64(Logic4::FromI64(5u, -7, true)), std::optional<int64_t>(-7));
  EXPECT_EQ(Logic4ToKnownI64(Logic4::FromU64(5u, 25u, false)), std::optional<int64_t>(25));
  EXPECT_EQ(Logic4ToKnownI64(Logic4::FromI64(64u, std::numeric_limits<int64_t>::min(), true)),
            std::optional<int64_t>(std::numeric_limits<int64_t>::min()));
  EXPECT_EQ(Logic4ToKnownI64(Logic4::AllX(8u, false)), std::nullopt);
  const Logic4 s8 = Logic4::FromI64(8u, -5, true);
  ExpectLogic4ExactEq(AlignOwned(Logic4(s8), 8u, false), s8.Resize(8u, false), "AlignOwnedSameW");
  ExpectLogic4ExactEq(AlignOwned(Logic4(s8), 16u, true), s8.Resize(16u, true), "AlignOwnedWiden");
  Logic4 scratch;
  const Logic4& same_ref = AlignRef(s8, 8u, true, scratch);
  EXPECT_EQ(&same_ref, &s8);
  const Logic4& diff_ref = AlignRef(s8, 16u, true, scratch);
  ExpectLogic4ExactEq(diff_ref, s8.Resize(16u, true), "AlignRefWiden");
}

}  // namespace
