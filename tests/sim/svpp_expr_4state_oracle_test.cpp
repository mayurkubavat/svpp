#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "svpp/base/logic4.hpp"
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

}  // namespace
