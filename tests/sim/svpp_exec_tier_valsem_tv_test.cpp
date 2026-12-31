// =============================================================================
// tests/sim/svpp_exec_tier_valsem_tv_test.cpp
//
// Core verification suite for:
//   1. `DesignLayoutCertificate` & check-free planar fast-path parity/throughput
//   2. `-ffp-contract=off` IEEE 754 non-FMA reproducibility (`SAFE-VALSEM-FP-CROSS-TIER`)
//   3. Differential oracle against `sv::valsem` + 154 live Lean 4 vectors (`eda-lean-valsem`)
//   4. Compiled `SimDesign` binary IR cache with SHA-256 integrity
//   (`SAFE-COMPILED-IR-RELOAD-EXPORT`)
//   5. Native fused C++20 4-state & 2-state tiers + standalone C/DPI-C export library
//   6. `informal` SEC translation validation (equiv proof + mutant CEX detection)
// =============================================================================

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <unistd.h>
#include <yyjson.h>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/valsem_oracle.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/dpi/dpi.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using namespace svpp;
using namespace svpp::frontend;
using namespace svpp::sim;

struct ScopedTempDir {
  std::filesystem::path dir;
  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<uint64_t> seq{0};
    const uint64_t id = seq.fetch_add(1u, std::memory_order_relaxed);
    dir = std::filesystem::temp_directory_path() /
          fmt::format("svpp_exec_tier_{}_{}_{}", tag, static_cast<long>(::getpid()), id);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

// Converts IEEE 1800 (aval, bval) to svpp::Logic4 (where val = aval ^ bval, xz = bval).
Logic4 Logic4FromAvalBval(uint32_t width, uint64_t aval, uint64_t bval, bool is_signed = false) {
  const uint64_t val = aval ^ bval;
  const uint32_t w = width == 0u ? 1u : width;
  if (w <= 32u) {
    return Logic4::FromWordPair(w, is_signed, static_cast<uint32_t>(val),
                                static_cast<uint32_t>(bval));
  }
  const std::array<uint32_t, 2> vw = {static_cast<uint32_t>(val & 0xFFFF'FFFFULL),
                                      static_cast<uint32_t>(val >> 32u)};
  const std::array<uint32_t, 2> xw = {static_cast<uint32_t>(bval & 0xFFFF'FFFFULL),
                                      static_cast<uint32_t>(bval >> 32u)};
  return Logic4::FromPlanesSpan(w, is_signed, vw, xw);
}

std::pair<uint64_t, uint64_t> Logic4ToAvalBvalPair(const Logic4& v) {
  uint64_t val = 0;
  uint64_t xz = 0;
  const auto vw = v.ValWords();
  const auto xw = v.XzWords();
  if (!vw.empty()) {
    val |= vw[0];
    xz |= xw[0];
  }
  if (vw.size() > 1u) {
    val |= static_cast<uint64_t>(vw[1]) << 32u;
    xz |= static_cast<uint64_t>(xw[1]) << 32u;
  }
  const uint64_t mask = (v.Width() >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << v.Width()) - 1ULL);
  return {(val ^ xz) & mask, xz & mask};
}

Logic4 ParseLeanVecObj(yyjson_val* obj, bool is_signed = false) {
  const auto w = static_cast<uint32_t>(yyjson_get_uint(yyjson_obj_get(obj, "width")));
  const uint64_t aval = yyjson_get_uint(yyjson_obj_get(obj, "aval"));
  const uint64_t bval = yyjson_get_uint(yyjson_obj_get(obj, "bval"));
  return Logic4FromAvalBval(w, aval, bval, is_signed);
}

std::string RunCmdStdout(const std::string& cmd, int& rc) {
  std::string out;
  // NOLINTNEXTLINE(bugprone-command-processor)
  FILE* pipe = popen(cmd.c_str(), "r");
  if (pipe == nullptr) {
    rc = -1;
    return out;
  }
  std::array<char, 1024> buf{};
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
    out += buf.data();
  }
  const int st = pclose(pipe);
  rc = WIFEXITED(st) ? WEXITSTATUS(st) : st;
  return out;
}

// =============================================================================
// 1. DesignLayoutCertificate & Verified Check-Free Planar Fast Path
// =============================================================================

TEST(SvppExecTierValsemTvTest, LayoutCertificateAndCheckFreeFastPathParity) {
  // Unit-check StateBuffer::BuildLayoutCertificate & unchecked planar accessors.
  StateBuffer buf;
  const SignalId s0 = buf.AddSignal(16, false, false, Logic4::FromU64(16, 0x1234u, false));
  const SignalId s1 = buf.AddSignal(32, true, false, Logic4::FromI64(32, -42, true));
  const SignalId s2 = buf.AddSignal(8, false, true, Logic4::AllX(8, false));
  (void)buf.AddArray(8, 4, false, false, Logic4::Zero(8, false));

  auto cert = buf.BuildLayoutCertificate();
  ASSERT_TRUE(cert.has_value()) << cert.error().Format();
  EXPECT_TRUE(cert->valid);
  EXPECT_TRUE(cert->Covers(buf));
  EXPECT_EQ(cert->signal_count, 3u);
  EXPECT_EQ(cert->array_count, 1u);
  EXPECT_FALSE(buf.HasAnyActiveForce());

  EXPECT_EQ(buf.ReadTwoStateUnforcedWordUnchecked(s0), 0x1234u);
  EXPECT_TRUE(buf.DepositTwoStateUnforcedWordUnchecked(s0, 0xABCDu));
  EXPECT_FALSE(buf.DepositTwoStateUnforcedWordUnchecked(s0, 0xABCDu));
  EXPECT_EQ(buf.ReadEffective(s0)->ToU64(), 0xABCDu);

  const auto [v2, x2] = buf.ReadEffectiveWordUnchecked(s2);
  EXPECT_EQ(x2 & 0xFFu, 0xFFu);
  EXPECT_EQ(v2 & 0xFFu, 0x00u);
  EXPECT_TRUE(buf.DepositWordUnchecked(s2, 0x5Au, 0x00u));
  EXPECT_EQ(buf.ReadEffective(s2)->ToU64(), 0x5Au);

  // Force / Release accurately maintains O(1) HasAnyActiveForce().
  ASSERT_TRUE(buf.Force(s1, Logic4::FromI64(32, 99, true)).has_value());
  EXPECT_TRUE(buf.HasAnyActiveForce());
  EXPECT_EQ(buf.ReadEffective(s1)->ToU64(), 99u);
  ASSERT_TRUE(buf.Release(s1).has_value());
  EXPECT_FALSE(buf.HasAnyActiveForce());
  const auto s1_u64 = buf.ReadEffective(s1)->ToU64();
  ASSERT_TRUE(s1_u64.has_value());
  EXPECT_EQ(static_cast<int32_t>(*s1_u64), -42);

  // End-to-end 64-lane pure 2-state RTL design exercising `two_state_cone_eligible` fast path.
  constexpr std::string_view kFastPathRtl = R"sv(
module lane2s #(parameter int ID = 0) (
  input  bit        clk,
  input  bit        rst,
  input  bit [31:0] din,
  output bit [31:0] acc
);
  bit [31:0] mix_a;
  bit [31:0] mix_b;
  bit [31:0] stage_r;

  always_comb begin
    mix_a = (din + 32'(ID * 17 + 5)) ^ (stage_r >> 2);
    mix_b = (mix_a + (mix_a << 3)) ^ (mix_a >> 5) ^ 32'(ID * 2654435761);
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      stage_r <= 32'(ID + 1);
      acc     <= 32'd0;
    end else begin
      stage_r <= mix_b;
      acc     <= acc + mix_b;
    end
  end
endmodule

module top;
  bit clk = 0;
  bit rst = 1;
  bit [31:0] din = 32'h1357_2468;
  bit [31:0] out0, out1, out2, out3, out4, out5, out6, out7;
  bit [31:0] out8, out9, out10, out11, out12, out13, out14, out15;
  bit [31:0] checksum;

  lane2s #(0)  u0 (.clk(clk), .rst(rst), .din(din), .acc(out0));  lane2s #(1)  u1 (.clk(clk), .rst(rst), .din(din), .acc(out1));
  lane2s #(2)  u2 (.clk(clk), .rst(rst), .din(din), .acc(out2));  lane2s #(3)  u3 (.clk(clk), .rst(rst), .din(din), .acc(out3));
  lane2s #(4)  u4 (.clk(clk), .rst(rst), .din(din), .acc(out4));  lane2s #(5)  u5 (.clk(clk), .rst(rst), .din(din), .acc(out5));
  lane2s #(6)  u6 (.clk(clk), .rst(rst), .din(din), .acc(out6));  lane2s #(7)  u7 (.clk(clk), .rst(rst), .din(din), .acc(out7));
  lane2s #(8)  u8 (.clk(clk), .rst(rst), .din(din), .acc(out8));  lane2s #(9)  u9 (.clk(clk), .rst(rst), .din(din), .acc(out9));
  lane2s #(10) u10(.clk(clk), .rst(rst), .din(din), .acc(out10)); lane2s #(11) u11(.clk(clk), .rst(rst), .din(din), .acc(out11));
  lane2s #(12) u12(.clk(clk), .rst(rst), .din(din), .acc(out12)); lane2s #(13) u13(.clk(clk), .rst(rst), .din(din), .acc(out13));
  lane2s #(14) u14(.clk(clk), .rst(rst), .din(din), .acc(out14)); lane2s #(15) u15(.clk(clk), .rst(rst), .din(din), .acc(out15));

  always_comb begin
    checksum = out0 ^ out1 ^ out2 ^ out3 ^ out4 ^ out5 ^ out6 ^ out7 ^
               out8 ^ out9 ^ out10 ^ out11 ^ out12 ^ out13 ^ out14 ^ out15;
  end

  initial begin
    for (int cyc = 0; cyc < 40; cyc = cyc + 1) begin
      if (cyc == 2) rst = 0;
      din = din + 32'h0001_0007;
      #5 clk = 1;
      #5 clk = 0;
    end
    $display("FASTPATH_CHK=%08h", checksum);
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("fastpath_2s.sv", std::string(kFastPathRtl));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const ir::PartitionPlan plan = ir::BuildPartitionPlan(*design, 4u);
  size_t eligible_cnt = 0;
  for (bool e : plan.two_state_cone_eligible) {
    if (e) {
      ++eligible_cnt;
    }
  }
  EXPECT_GE(eligible_cnt, 32u) << "expected 16 comb + 16 ff two-state cones eligible";

  RunOptions scalar_opts;
  scalar_opts.backend = BackendKind::kCpuScalar;
  Kernel k_scalar(*design, scalar_opts);
  ASSERT_TRUE(k_scalar.LayoutCertificate().Covers(k_scalar.State()));
  auto r_scalar = k_scalar.Run();
  ASSERT_TRUE(r_scalar.has_value()) << r_scalar.error().Format();
  EXPECT_GT(k_scalar.FastPathEvalCount(), 0u);

  for (uint32_t workers : {1u, 2u, 4u}) {
    RunOptions par_opts;
    par_opts.backend = BackendKind::kCpuParallel;
    par_opts.threads = workers;
    Kernel k_par(*design, par_opts);
    ASSERT_TRUE(k_par.LayoutCertificate().Covers(k_par.State()));
    auto r_par = k_par.Run();
    ASSERT_TRUE(r_par.has_value()) << r_par.error().Format();
    EXPECT_GT(k_par.FastPathEvalCount(), 0u);
    EXPECT_EQ(r_par->stdout_text, r_scalar->stdout_text);
    EXPECT_EQ(k_par.State(), k_scalar.State());
  }
}

// =============================================================================
// 2. IEEE 754 `-ffp-contract=off` Reproducibility (`SAFE-VALSEM-FP-CROSS-TIER`)
// =============================================================================

TEST(SvppExecTierValsemTvTest, FpNoContractReproducibilityAcrossTiers) {
  // Classic FMA-vs-non-FMA discriminator:
  //   a = 1.0 + 2^-27, b = 1.0 + 2^-27, c = -(1.0 + 2^-26).
  // Exact product a*b = 1 + 2^-26 + 2^-54.
  // With `-ffp-contract=off`: round(a*b) = 1 + 2^-26, so round(a*b) + c == +0.0 (bits = 0).
  // With FMA contraction:     fma(a,b,c) == 2^-54 != 0.0!
  const double a = 1.0 + std::ldexp(1.0, -27);
  const double b = 1.0 + std::ldexp(1.0, -27);
  const double c = -(1.0 + std::ldexp(1.0, -26));

  const double uncontracted = sv::valsem::UncontractedMulAddReal(a, b, c);
  EXPECT_EQ(sv::valsem::RealToBits(uncontracted), 0ULL);
  const double local_eval = a * b + c;
  EXPECT_EQ(sv::valsem::RealToBits(local_eval), 0ULL);
  EXPECT_NE(sv::valsem::RealToBits(std::fma(a, b, c)), 0ULL);

  // Same discriminator in IEEE 754 binary32 (`shortreal`): 1 + 2^-12.
  const float fa = 1.0f + std::ldexp(1.0f, -12);
  const float fb = 1.0f + std::ldexp(1.0f, -12);
  const float fc = -(1.0f + std::ldexp(1.0f, -11));
  EXPECT_EQ(sv::valsem::ShortRealToBits(sv::valsem::UncontractedMulAddShortReal(fa, fb, fc)), 0u);
  EXPECT_EQ(sv::valsem::ShortRealToBits(fa * fb + fc), 0u);
  EXPECT_NE(sv::valsem::ShortRealToBits(std::fma(fa, fb, fc)), 0u);

  // Verify live SV `real` evaluation + DPI-C `real` ABI produce identical bit patterns.
  constexpr std::string_view kFpSv = R"sv(
module top;
  import "DPI-C" function real dpi_uncontracted_muladd(input real a, input real b, input real c);
  real a, b, c, sv_res, dpi_res;
  logic [63:0] sv_bits, dpi_bits;
  initial begin
    a = $bitstoreal(64'h3ff0000002000000); // 1.0 + 2^-27
    b = $bitstoreal(64'h3ff0000002000000); // 1.0 + 2^-27
    c = $bitstoreal(64'hbff0000004000000); // -(1.0 + 2^-26)
    sv_res = a * b + c;
    dpi_res = dpi_uncontracted_muladd(a, b, c);
    sv_bits = $realtobits(sv_res);
    dpi_bits = $realtobits(dpi_res);
    $display("FP_SV=%016h FP_DPI=%016h", sv_bits, dpi_bits);
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("fp_nocontract.sv", std::string(kFpSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  dpi::DpiRuntime dpi_rt;
  ASSERT_TRUE(dpi_rt.LoadLibrary(SVPP_EXEC_TIER_DPI_LIB_PATH).has_value());
  dpi_rt.Attach(*design, kernel);

  auto rr = kernel.Run();
  ASSERT_TRUE(rr.has_value()) << rr.error().Format();
  EXPECT_NE(rr->stdout_text.find("FP_SV=0000000000000000 FP_DPI=0000000000000000"),
            std::string::npos)
      << rr->stdout_text;
}

// =============================================================================
// 3. Independent `sv::valsem` + Live Lean 4 154-Vector Oracle
// =============================================================================

TEST(SvppExecTierValsemTvTest, ValsemIndependentOracleAndLean154Vectors) {
  std::filesystem::path lean_bin;
  if (const char* env_bin = std::getenv("EDA_LEAN_VALSEM_BIN");
      env_bin != nullptr && env_bin[0] != '\0' && std::filesystem::exists(env_bin)) {
    lean_bin = env_bin;
  } else {
    const std::filesystem::path local_bin =
        "/Users/mkubavat/Silicon/git/EDA-Lean/.lake/build/bin/eda-lean-valsem";
    if (std::filesystem::exists(local_bin)) {
      lean_bin = local_bin;
    }
  }
  if (lean_bin.empty()) {
    // Standalone CI without sibling EDA-Lean build: verify core sv::valsem §11.4.5 law directly.
    const auto lhs = sv::valsem::BitVec4::FromLogic4(Logic4FromAvalBval(8, 0xB5u, 0x01u));
    const auto rhs = sv::valsem::BitVec4::FromLogic4(Logic4FromAvalBval(8, 0xA5u, 0x00u));
    const auto [ga, gb] = Logic4ToAvalBvalPair(sv::valsem::RefEq(lhs, rhs).ToLogic4());
    EXPECT_EQ(ga, 0ULL);
    EXPECT_EQ(gb, 0ULL);
    GTEST_SKIP() << "eda-lean-valsem binary not present (set EDA_LEAN_VALSEM_BIN)";
  }

  int rc = 0;
  const std::string json_txt = RunCmdStdout(lean_bin.string(), rc);
  ASSERT_EQ(rc, 0) << "eda-lean-valsem exited with rc=" << rc;

  yyjson_doc* doc = yyjson_read(json_txt.data(), json_txt.size(), 0);
  ASSERT_NE(doc, nullptr);
  yyjson_val* root = yyjson_doc_get_root(doc);
  ASSERT_NE(root, nullptr);

  size_t total_checked = 0;

  // Helper: compare Logic4 result against expected Lean vector and sv::valsem reference.
  auto check_logic4 = [](const Logic4& got, const Logic4& expected, const std::string& label) {
    const auto [ga, gb] = Logic4ToAvalBvalPair(got);
    const auto [ea, eb] = Logic4ToAvalBvalPair(expected);
    EXPECT_EQ(got.Width(), expected.Width()) << label;
    EXPECT_EQ(ga, ea) << "aval mismatch on " << label;
    EXPECT_EQ(gb, eb) << "bval mismatch on " << label;
  };

  // 3a. Bitwise (56 vectors)
  yyjson_val* arr = yyjson_obj_get(root, "bitwise");
  ASSERT_NE(arr, nullptr);
  size_t idx = 0, max = 0;
  yyjson_val* item = nullptr;
  yyjson_arr_foreach(arr, idx, max, item) {
    const std::string op = yyjson_get_str(yyjson_obj_get(item, "op"));
    const std::string lbl = yyjson_get_str(yyjson_obj_get(item, "label"));
    const Logic4 lhs = ParseLeanVecObj(yyjson_obj_get(item, "lhs"));
    const Logic4 exp = ParseLeanVecObj(yyjson_obj_get(item, "expected"));
    const auto bl = sv::valsem::BitVec4::FromLogic4(lhs);
    if (op == "not4") {
      check_logic4(sv::valsem::RefBitNot(bl).ToLogic4(), exp, "valsem:" + lbl);
    } else {
      const Logic4 rhs = ParseLeanVecObj(yyjson_obj_get(item, "rhs"));
      const auto br = sv::valsem::BitVec4::FromLogic4(rhs);
      if (op == "and4") {
        check_logic4(sv::valsem::RefBitAnd(bl, br).ToLogic4(), exp, "valsem:" + lbl);
      } else if (op == "or4") {
        check_logic4(sv::valsem::RefBitOr(bl, br).ToLogic4(), exp, "valsem:" + lbl);
      } else if (op == "xor4") {
        check_logic4(sv::valsem::RefBitXor(bl, br).ToLogic4(), exp, "valsem:" + lbl);
      }
    }
    ++total_checked;
  }

  // 3b. Arithmetic (18 vectors)
  arr = yyjson_obj_get(root, "arithmetic");
  yyjson_arr_foreach(arr, idx, max, item) {
    const std::string op = yyjson_get_str(yyjson_obj_get(item, "op"));
    const std::string lbl = yyjson_get_str(yyjson_obj_get(item, "label"));
    const auto bl = sv::valsem::BitVec4::FromLogic4(ParseLeanVecObj(yyjson_obj_get(item, "lhs")));
    const auto br = sv::valsem::BitVec4::FromLogic4(ParseLeanVecObj(yyjson_obj_get(item, "rhs")));
    const Logic4 exp = ParseLeanVecObj(yyjson_obj_get(item, "expected"));
    if (op == "add4") {
      check_logic4(sv::valsem::RefAdd(bl, br).ToLogic4(), exp, "valsem:" + lbl);
    } else if (op == "sub4") {
      check_logic4(sv::valsem::RefSub(bl, br).ToLogic4(), exp, "valsem:" + lbl);
    } else if (op == "mul4") {
      check_logic4(sv::valsem::RefMul(bl, br).ToLogic4(), exp, "valsem:" + lbl);
    }
    ++total_checked;
  }

  // 3c. Shifts (12 vectors)
  arr = yyjson_obj_get(root, "shifts");
  yyjson_arr_foreach(arr, idx, max, item) {
    const std::string op = yyjson_get_str(yyjson_obj_get(item, "op"));
    const std::string lbl = yyjson_get_str(yyjson_obj_get(item, "label"));
    const bool sg = yyjson_get_bool(yyjson_obj_get(item, "signed"));
    const auto bl =
        sv::valsem::BitVec4::FromLogic4(ParseLeanVecObj(yyjson_obj_get(item, "lhs"), sg));
    const auto ba = sv::valsem::BitVec4::FromLogic4(ParseLeanVecObj(yyjson_obj_get(item, "amt")));
    const Logic4 exp = ParseLeanVecObj(yyjson_obj_get(item, "expected"), sg);
    if (op == "shl4") {
      check_logic4(sv::valsem::RefShl(bl, ba).ToLogic4(), exp, "valsem:" + lbl);
    } else if (op == "shr4") {
      check_logic4(sv::valsem::RefShr(bl, ba).ToLogic4(), exp, "valsem:" + lbl);
    } else if (op == "ashr4") {
      check_logic4(sv::valsem::RefAShr(bl, ba).ToLogic4(), exp, "valsem:" + lbl);
    }
    ++total_checked;
  }

  // 3d. Comparisons (40 vectors: eq4, caseEq4, wildEq4, wildNeq4)
  arr = yyjson_obj_get(root, "comparisons");
  yyjson_arr_foreach(arr, idx, max, item) {
    const std::string op = yyjson_get_str(yyjson_obj_get(item, "op"));
    const std::string lbl = yyjson_get_str(yyjson_obj_get(item, "label"));
    const auto bl = sv::valsem::BitVec4::FromLogic4(ParseLeanVecObj(yyjson_obj_get(item, "lhs")));
    const auto br = sv::valsem::BitVec4::FromLogic4(ParseLeanVecObj(yyjson_obj_get(item, "rhs")));
    const Logic4 exp = ParseLeanVecObj(yyjson_obj_get(item, "expected"));
    if (op == "eq4") {
      check_logic4(sv::valsem::RefEq(bl, br).ToLogic4(), exp, "valsem:" + lbl);
    } else if (op == "caseEq4") {
      check_logic4(sv::valsem::RefCaseEq(bl, br).ToLogic4(), exp, "valsem:" + lbl);
    } else if (op == "wildEq4") {
      check_logic4(sv::valsem::RefWildEq(bl, br).ToLogic4(), exp, "valsem:" + lbl);
    } else if (op == "wildNeq4") {
      check_logic4(sv::valsem::RefWildNeq(bl, br).ToLogic4(), exp, "valsem:" + lbl);
    }
    ++total_checked;
  }

  // 3e. X-prop merges (6 vectors: tmerge vs xmerge inside live SV Kernel!)
  arr = yyjson_obj_get(root, "xprop_merges");
  yyjson_arr_foreach(arr, idx, max, item) {
    const std::string lbl = yyjson_get_str(yyjson_obj_get(item, "label"));
    const std::string sel_sv = yyjson_get_str(yyjson_obj_get(yyjson_obj_get(item, "sel"), "sv"));
    const std::string tb_sv =
        yyjson_get_str(yyjson_obj_get(yyjson_obj_get(item, "t_branch"), "sv"));
    const std::string fb_sv =
        yyjson_get_str(yyjson_obj_get(yyjson_obj_get(item, "f_branch"), "sv"));
    const Logic4 exp_tmerge = ParseLeanVecObj(yyjson_obj_get(item, "mux_tmerge"));
    const Logic4 exp_xmerge = ParseLeanVecObj(yyjson_obj_get(item, "mux_xmerge"));
    const std::string sv = fmt::format(
        "module top; logic sel; logic [7:0] t, f, y;\n"
        "always_comb begin if (sel) y = t; else y = f; end\n"
        "initial begin sel = {}; t = {}; f = {}; #1; $finish; end endmodule\n",
        sel_sv, tb_sv, fb_sv);
    auto des = CompileString("xprop_" + lbl + ".sv", sv);
    ASSERT_TRUE(des.has_value()) << des.error().Format();
    for (const auto& [mode, exp_v] : std::array<std::pair<XPropMode, Logic4>, 2>{
             {{XPropMode::kTMerge, exp_tmerge}, {XPropMode::kXMerge, exp_xmerge}}}) {
      RunOptions ro;
      ro.xprop.mode = mode;
      Kernel k(*des, ro);
      ASSERT_TRUE(k.Run().has_value());
      const auto y_sig = des->FindSignal("top.y");
      ASSERT_TRUE(y_sig.has_value());
      check_logic4(*k.State().ReadEffective(*y_sig), exp_v, "xprop:" + lbl);
    }
    ++total_checked;
  }

  // 3f. Extensions (8 vectors)
  arr = yyjson_obj_get(root, "extensions");
  yyjson_arr_foreach(arr, idx, max, item) {
    const std::string lbl = yyjson_get_str(yyjson_obj_get(item, "label"));
    const bool sg = yyjson_get_bool(yyjson_obj_get(item, "signed"));
    const Logic4 in_v = ParseLeanVecObj(yyjson_obj_get(item, "input"), sg);
    const Logic4 exp = ParseLeanVecObj(yyjson_obj_get(item, "expected"), sg);
    check_logic4(in_v.Resize(exp.Width(), sg), exp, "ext:" + lbl);
    check_logic4(sv::valsem::BitVec4::FromLogic4(in_v).Resize(exp.Width(), sg).ToLogic4(), exp,
                 "valsem_ext:" + lbl);
    ++total_checked;
  }

  // 3g. Two-state specialization (9 vectors)
  arr = yyjson_obj_get(root, "two_state_specialization");
  yyjson_arr_foreach(arr, idx, max, item) {
    const std::string op = yyjson_get_str(yyjson_obj_get(item, "op"));
    const bool sg = (op == "ashr4");
    const auto bl =
        sv::valsem::BitVec4::FromLogic4(ParseLeanVecObj(yyjson_obj_get(item, "lhs"), sg));
    const Logic4 exp = ParseLeanVecObj(yyjson_obj_get(item, "expected"), sg);
    if (op == "shl4" || op == "shr4" || op == "ashr4") {
      const auto ba = sv::valsem::BitVec4::FromLogic4(ParseLeanVecObj(yyjson_obj_get(item, "amt")));
      const Logic4 got = (op == "shl4")   ? sv::valsem::RefShl(bl, ba).ToLogic4()
                         : (op == "shr4") ? sv::valsem::RefShr(bl, ba).ToLogic4()
                                          : sv::valsem::RefAShr(bl, ba).ToLogic4();
      check_logic4(got, exp, "2s:" + op);
    } else {
      const auto br = sv::valsem::BitVec4::FromLogic4(ParseLeanVecObj(yyjson_obj_get(item, "rhs")));
      Logic4 got = Logic4::Zero(32);
      if (op == "and4") {
        got = sv::valsem::RefBitAnd(bl, br).ToLogic4();
      } else if (op == "or4") {
        got = sv::valsem::RefBitOr(bl, br).ToLogic4();
      } else if (op == "xor4") {
        got = sv::valsem::RefBitXor(bl, br).ToLogic4();
      } else if (op == "add4") {
        got = sv::valsem::RefAdd(bl, br).ToLogic4();
      } else if (op == "sub4") {
        got = sv::valsem::RefSub(bl, br).ToLogic4();
      } else if (op == "mul4") {
        got = sv::valsem::RefMul(bl, br).ToLogic4();
      }
      check_logic4(got, exp, "2s:" + op);
    }
    ++total_checked;
  }

  // 3h. Encoding roundtrips (5 vectors: svLogicVecVal <-> svpp::Logic4)
  arr = yyjson_obj_get(root, "encoding_roundtrips");
  yyjson_arr_foreach(arr, idx, max, item) {
    const std::string sym = yyjson_get_str(yyjson_obj_get(item, "symbol"));
    const Logic4 v = ParseLeanVecObj(yyjson_obj_get(item, "svLogicVecVal"));
    const auto sv_vec = dpi::Logic4ToSvLogicVec(v);
    const Logic4 rt = dpi::SvLogicVecToLogic4(sv_vec.data(), v.Width(), false);
    check_logic4(rt, v, "enc_rt:" + sym);
    ++total_checked;
  }

  yyjson_doc_free(doc);
  EXPECT_EQ(total_checked, 154u) << "must verify all 154 Lean 4 valsem vectors";
}

// =============================================================================
// 4. Compiled `SimDesign` IR Cache + SHA-256 Integrity & Tamper Rejection
// =============================================================================

TEST(SvppExecTierValsemTvTest, CompiledIrCacheSha256ReloadAndTamperReject) {
  ScopedTempDir tmp("ir_cache");
  constexpr std::string_view kSv = R"sv(
module top;
  logic clk = 0;
  logic rst_n = 0;
  logic [15:0] din = 16'h0011;
  logic [15:0] acc;
  logic [15:0] mix;

  always_comb mix = (din ^ 16'hA55A) + (acc >> 1);
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) acc <= 16'h0001;
    else        acc <= acc + mix;
  end

  initial begin
    #5 clk = 1; #5 clk = 0; rst_n = 1;
    for (int i = 0; i < 8; i = i + 1) begin
      din = din + 16'h0103;
      #5 clk = 1; #5 clk = 0;
    end
    $display("IRCACHE_ACC=%04h MIX=%04h", acc, mix);
    $finish;
  end
endmodule
)sv";

  auto orig_design = CompileString("cache_dut.sv", std::string(kSv));
  ASSERT_TRUE(orig_design.has_value()) << orig_design.error().Format();

  const std::string src_fp = ComputeSha256Hex(kSv);
  EXPECT_EQ(src_fp.size(), 64u);

  const std::filesystem::path cache_path = tmp.dir / "design.svir";
  auto meta = SaveSimDesignCache(*orig_design, cache_path, src_fp);
  ASSERT_TRUE(meta.has_value()) << meta.error().Format();
  EXPECT_EQ(meta->schema_version, kIrCacheSchemaVersion);
  EXPECT_EQ(meta->content_sha256.size(), 64u);
  EXPECT_EQ(meta->source_fingerprint, src_fp);

  IrCacheMetadata loaded_meta;
  auto cached_design = LoadSimDesignCache(cache_path, src_fp, &loaded_meta);
  ASSERT_TRUE(cached_design.has_value()) << cached_design.error().Format();
  EXPECT_EQ(loaded_meta.content_sha256, meta->content_sha256);

  // Bit-identical execution: source vs cached IR!
  Kernel k_orig(*orig_design);
  Kernel k_cached(*cached_design);
  auto r_orig = k_orig.Run();
  auto r_cached = k_cached.Run();
  ASSERT_TRUE(r_orig.has_value()) << r_orig.error().Format();
  ASSERT_TRUE(r_cached.has_value()) << r_cached.error().Format();
  EXPECT_EQ(r_cached->stdout_text, r_orig->stdout_text);
  EXPECT_EQ(k_cached.State(), k_orig.State());

  // Stale source fingerprint must be rejected.
  auto stale = LoadSimDesignCache(cache_path, ComputeSha256Hex("modified_source"));
  EXPECT_FALSE(stale.has_value());

  // Single-bit payload tamper must fail SHA-256 verification.
  std::ifstream ifs(cache_path, std::ios::binary);
  ifs.seekg(0, std::ios::end);
  const std::streampos end_pos = ifs.tellg();
  std::vector<uint8_t> bytes;
  if (end_pos > 0) {
    ifs.seekg(0, std::ios::beg);
    bytes.resize(static_cast<size_t>(end_pos));
    ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<size_t>(ifs.gcount()));
  }
  ASSERT_GT(bytes.size(), 64u);
  bytes.back() ^= 0x01u;
  const std::filesystem::path bad_path = tmp.dir / "tampered.svir";
  {
    std::ofstream ofs(bad_path, std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
  }
  auto tampered = LoadSimDesignCache(bad_path, src_fp);
  EXPECT_FALSE(tampered.has_value());
}

// =============================================================================
// 5. Native Fused C++20 4-State & 2-State Tier + Standalone C/DPI-C Export Lib
// =============================================================================

TEST(SvppExecTierValsemTvTest, NativeFused4StateAnd2StateExportLibraryParity) {
  ScopedTempDir tmp("native_export");

  // 5a. 4-state RTL (including X propagation & sequential flip-flops).
  constexpr std::string_view kRtl4s = R"sv(
module dut4s(input logic clk, input logic rst, input logic [15:0] a, input logic [15:0] b,
             output logic [15:0] comb_y, output logic [15:0] reg_q);
  always_comb comb_y = (a ^ b) + (reg_q & 16'h00FF);
  always_ff @(posedge clk) begin
    if (rst) reg_q <= 16'h0005;
    else     reg_q <= reg_q + comb_y;
  end
endmodule
)sv";

  auto d4 = CompileString("dut4s.sv", std::string(kRtl4s));
  ASSERT_TRUE(d4.has_value()) << d4.error().Format();
  EXPECT_FALSE(CanSpecializeDesignTwoState(*d4));

  auto art4 = EmitNativeFusedModel(
      *d4, tmp.dir / "m4s",
      {.mode = NativeCodegenMode::kFused4State, .model_prefix = "dut4s_model"});
  ASSERT_TRUE(art4.has_value()) << art4.error().Format();
  auto lib4 = CompileNativeEmbedLibrary(*art4, tmp.dir / "libdut4s_model.dylib");
  ASSERT_TRUE(lib4.has_value()) << lib4.error().Format();
  auto mh4 = NativeModelHandle::Load(*lib4, "dut4s_model");
  ASSERT_TRUE(mh4.has_value()) << mh4.error().Format();
  EXPECT_FALSE(mh4->IsTwoState());

  // 5b. Pure 2-state RTL (proved 2-state specialization `bval == 0`).
  constexpr std::string_view kRtl2s = R"sv(
module dut2s(input bit clk, input bit rst, input bit [15:0] a, input bit [15:0] b,
             output bit [15:0] comb_y, output bit [15:0] reg_q);
  always_comb comb_y = (a ^ b) + (reg_q & 16'h00FF);
  always_ff @(posedge clk) begin
    if (rst) reg_q <= 16'h0005;
    else     reg_q <= reg_q + comb_y;
  end
endmodule
)sv";

  auto d2 = CompileString("dut2s.sv", std::string(kRtl2s));
  ASSERT_TRUE(d2.has_value()) << d2.error().Format();
  EXPECT_TRUE(CanSpecializeDesignTwoState(*d2));

  auto art2 = EmitNativeFusedModel(
      *d2, tmp.dir / "m2s",
      {.mode = NativeCodegenMode::kFused2State, .model_prefix = "dut2s_model"});
  ASSERT_TRUE(art2.has_value()) << art2.error().Format();
  EXPECT_TRUE(art2->proved_two_state);
  auto lib2 = CompileNativeEmbedLibrary(*art2, tmp.dir / "libdut2s_model.dylib");
  ASSERT_TRUE(lib2.has_value()) << lib2.error().Format();
  auto mh2 = NativeModelHandle::Load(*lib2, "dut2s_model");
  ASSERT_TRUE(mh2.has_value()) << mh2.error().Format();
  EXPECT_TRUE(mh2->IsTwoState());

  // Cycle-by-cycle parity against `interp_4state` and `parallel_varying_workers`!
  constexpr std::string_view kTbRef = R"sv(
module tb;
  bit clk = 0; bit rst = 1; bit [15:0] a = 16'h0010; bit [15:0] b = 16'h0025;
  bit [15:0] comb_y; bit [15:0] reg_q;
  always_comb comb_y = (a ^ b) + (reg_q & 16'h00FF);
  always_ff @(posedge clk) begin
    if (rst) reg_q <= 16'h0005;
    else     reg_q <= reg_q + comb_y;
  end
  initial begin
    #5 clk = 1; #5 clk = 0; $display("C0 %04h %04h", comb_y, reg_q);
    rst = 0;
    for (int i = 1; i <= 6; i = i + 1) begin
      a = a + 16'h0107;
      b = b ^ 16'h0033;
      #5 clk = 1; #5 clk = 0;
      $display("C%0d %04h %04h", i, comb_y, reg_q);
    end
    $finish;
  end
endmodule
)sv";

  auto tb_des = CompileString("tb_ref.sv", std::string(kTbRef));
  ASSERT_TRUE(tb_des.has_value()) << tb_des.error().Format();
  Kernel k_interp(*tb_des, {.backend = BackendKind::kCpuScalar});
  Kernel k_par(*tb_des, {.backend = BackendKind::kCpuParallel, .threads = 4u});
  auto r_interp = k_interp.Run();
  auto r_par = k_par.Run();
  ASSERT_TRUE(r_interp.has_value());
  ASSERT_TRUE(r_par.has_value());
  EXPECT_EQ(r_interp->stdout_text, r_par->stdout_text);

  // Drive both native 4-state and native 2-state dylibs with the exact same stimulus.
  auto drive_native = [](NativeModelHandle& mh, std::string_view pfx) -> std::string {
    const uint32_t i_rst = *mh.FindSignal(std::string(pfx) + ".rst");
    const uint32_t i_a = *mh.FindSignal(std::string(pfx) + ".a");
    const uint32_t i_b = *mh.FindSignal(std::string(pfx) + ".b");
    const uint32_t i_y = *mh.FindSignal(std::string(pfx) + ".comb_y");
    const uint32_t i_q = *mh.FindSignal(std::string(pfx) + ".reg_q");
    uint16_t a = 0x0010u;
    uint16_t b = 0x0025u;
    mh.SetU64(i_rst, 1u);
    mh.SetU64(i_a, a);
    mh.SetU64(i_b, b);
    mh.Step();
    std::ostringstream oss;
    oss << fmt::format("C0 {:04x} {:04x}\n", mh.GetU64(i_y), mh.GetU64(i_q));
    mh.SetU64(i_rst, 0u);
    for (int i = 1; i <= 6; ++i) {
      a = static_cast<uint16_t>(a + 0x0107u);
      b = static_cast<uint16_t>(b ^ 0x0033u);
      mh.SetU64(i_a, a);
      mh.SetU64(i_b, b);
      mh.Step();
      oss << fmt::format("C{} {:04x} {:04x}\n", i, mh.GetU64(i_y), mh.GetU64(i_q));
    }
    return oss.str();
  };

  EXPECT_EQ(drive_native(*mh4, "dut4s"), r_interp->stdout_text);
  EXPECT_EQ(drive_native(*mh2, "dut2s"), r_interp->stdout_text);

  // Verify 4-state X propagation inside native fused 4-state model.
  const auto opt_a = mh4->FindSignal("dut4s.a");
  const auto opt_y = mh4->FindSignal("dut4s.comb_y");
  ASSERT_TRUE(opt_a.has_value());
  ASSERT_TRUE(opt_y.has_value());
  mh4->Set4State(*opt_a, 0xFFFFu, 0xFFFFu);  // all X
  mh4->Eval();
  const auto [xa, xb] = mh4->Get4State(*opt_y);
  EXPECT_EQ(xa & 0xFFFFu, 0xFFFFu);
  EXPECT_EQ(xb & 0xFFFFu, 0xFFFFu);
}

// =============================================================================
// 6. InFormal SEC Translation Validation (Equivalence Proof + Mutant CEX)
// =============================================================================

TEST(SvppExecTierValsemTvTest, RejectsUnsubstantiatedInformalSecResults) {
  ScopedTempDir tmp("sec_controls");
  auto design =
      CompileString("dut.sv", "module dut(input bit a, output bit y); assign y=a; endmodule");
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const auto solver = tmp.dir / "test solver";
  const auto run = [&](const std::string& report, int code) {
    std::ofstream script(solver);
    script << "#!/bin/sh\ncat <<'END_REPORT'\n" << report << "\nEND_REPORT\nexit " << code << '\n';
    script.close();
    std::error_code ec;
    std::filesystem::permissions(solver, std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::add, ec);
    EXPECT_FALSE(ec) << ec.message();
    return RunInformalSecValidation(*design, tmp.dir, true, false, solver);
  };
  const auto model = (tmp.dir / "sec_miter_equiv.btor2").string();
  const auto prefix =
      R"({"schema":"informal.check/1","model":")" + model +
      R"(","winner":"informal-kind","runs":[{"engine":"informal-kind","verdict":"safe"},{"engine":"informal-bmc","verdict":"unknown"}],)";
  const std::string valid = prefix + R"("verdict":"safe"})";
  auto accepted = run(valid, 20);
  ASSERT_TRUE(accepted.has_value()) << accepted.error().Format();
  EXPECT_TRUE(accepted->equivalent);
  EXPECT_FALSE(accepted->counterexample_found);
  EXPECT_FALSE(run("", 20).has_value());
  EXPECT_FALSE(run(valid, 10).has_value());
  EXPECT_FALSE(run(valid, 1).has_value());
  EXPECT_FALSE(run(valid + " trailing", 20).has_value());
  EXPECT_FALSE(run(prefix + R"("verdict":"unknown"})", 0).has_value());
  EXPECT_FALSE(run(prefix + R"("verdict":"unsafe"})", 10).has_value());
  EXPECT_FALSE(run(prefix + R"("verdict":"safe","verdict":"unsafe"})", 20).has_value());
  std::string wrong_winner = valid;
  wrong_winner.replace(wrong_winner.find("informal-kind"), 13, "informal-bmc");
  EXPECT_FALSE(run(wrong_winner, 20).has_value());
  std::string other = valid;
  other.replace(other.find(model), model.size(), "another-model.btor2");
  EXPECT_FALSE(run(other, 20).has_value());
  std::string conflict = valid;
  conflict.replace(conflict.find("unknown"), 7, "unsafe");
  EXPECT_FALSE(run(conflict, 20).has_value());
}

TEST(SvppExecTierValsemTvTest, InformalSecTranslationValidationAndMutantDetection) {
  ScopedTempDir tmp("sec_tv");
  constexpr std::string_view kSecDut = R"sv(
module sec_alu(input bit clk, input bit rst, input bit [7:0] a, input bit [7:0] b,
               output bit [7:0] y, output bit [7:0] acc);
  always_comb y = (a ^ b) + (acc & 8'h0F);
  always_ff @(posedge clk) begin
    if (rst) acc <= 8'd0;
    else     acc <= acc + y;
  end
endmodule
)sv";

  auto design = CompileString("sec_alu.sv", std::string(kSecDut));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Always verify Btor2 SEC miter emission (works even without external solver).
  auto eq_btor = EmitBtor2SecMiter(*design, /*specialize_two_state=*/true, /*inject_mutant=*/false);
  ASSERT_TRUE(eq_btor.has_value()) << eq_btor.error().Format();
  EXPECT_NE(eq_btor->find(" bad "), std::string::npos);
  auto mut_btor = EmitBtor2SecMiter(*design, /*specialize_two_state=*/true, /*inject_mutant=*/true);
  ASSERT_TRUE(mut_btor.has_value()) << mut_btor.error().Format();
  EXPECT_NE(mut_btor->find(" bad "), std::string::npos);

  // An explicit solver takes precedence over a configured or default executable.
  // A broken path is a setup error and must never trigger the optional-tool skip.
  auto missing = RunInformalSecValidation(*design, tmp.dir, true, false, tmp.dir / "absent");
  ASSERT_FALSE(missing.has_value());
  EXPECT_NE(missing.error().message.find("invalid informal executable"), std::string::npos);

  // The miter currently builds both sides from the same IR. Check the solver
  // contract here. Native model parity is tested separately above.
  auto eq_res = RunInformalSecValidation(*design, tmp.dir, /*specialize_two_state=*/true,
                                         /*inject_mutant=*/false);
  if (!eq_res.has_value() &&
      eq_res.error().message.find("informal binary not found") != std::string::npos) {
    GTEST_SKIP() << eq_res.error().message;
  }
  ASSERT_TRUE(eq_res.has_value()) << eq_res.error().Format();
  if (const char* configured = std::getenv("SVPP_INFORMAL_BIN");
      configured != nullptr && configured[0] != '\0') {
    EXPECT_EQ(eq_res->solver_used, configured);
  }
  EXPECT_TRUE(eq_res->equivalent) << eq_res->solver_output;
  EXPECT_FALSE(eq_res->counterexample_found) << eq_res->solver_output;

  // Flipping one next-state bit must produce a counterexample.
  auto mut_res = RunInformalSecValidation(*design, tmp.dir, /*specialize_two_state=*/true,
                                          /*inject_mutant=*/true);
  ASSERT_TRUE(mut_res.has_value()) << mut_res.error().Format();
  EXPECT_EQ(mut_res->solver_used, eq_res->solver_used);
  EXPECT_FALSE(mut_res->equivalent) << mut_res->solver_output;
  EXPECT_TRUE(mut_res->counterexample_found) << mut_res->solver_output;
}

TEST(SvppExecTierValsemTvTest, NativeFused4StateTwoStateSliceOobAndUnknownIndexParity) {
  ScopedTempDir tmp("native_2s_slice");
  constexpr std::string_view kDut = R"sv(
module dut_slice(
  input  logic        clk,
  input  bit   [7:0]  b2,
  input  logic [7:0]  l4,
  input  logic [3:0]  idx,
  output logic [3:0]  out_b_plus,
  output logic [3:0]  out_b_minus,
  output logic [3:0]  out_l_plus
);
  always_comb begin
    out_b_plus  = b2[idx +: 4];
    out_b_minus = b2[idx -: 4];
    out_l_plus  = l4[idx +: 4];
  end
endmodule
)sv";
  auto des = CompileString("dut_slice.sv", std::string(kDut));
  ASSERT_TRUE(des.has_value()) << des.error().Format();
  auto art = EmitNativeFusedModel(
      *des, tmp.dir / "m_slice",
      {.mode = NativeCodegenMode::kFused4State, .model_prefix = "dut_slice_model"});
  ASSERT_TRUE(art.has_value()) << art.error().Format();
  auto lib = CompileNativeEmbedLibrary(*art, tmp.dir / "libdut_slice_model.dylib");
  ASSERT_TRUE(lib.has_value()) << lib.error().Format();
  auto mh = NativeModelHandle::Load(*lib, "dut_slice_model");
  ASSERT_TRUE(mh.has_value()) << mh.error().Format();

  const uint32_t i_b2 = *mh->FindSignal("dut_slice.b2");
  const uint32_t i_l4 = *mh->FindSignal("dut_slice.l4");
  const uint32_t i_idx = *mh->FindSignal("dut_slice.idx");
  const uint32_t o_bp = *mh->FindSignal("dut_slice.out_b_plus");
  const uint32_t o_bm = *mh->FindSignal("dut_slice.out_b_minus");
  const uint32_t o_lp = *mh->FindSignal("dut_slice.out_l_plus");

  mh->Set4State(i_b2, 0xA5u, 0u);
  mh->Set4State(i_l4, 0xA5u, 0u);
  // 1. X index: 2-state base yields known 0 (bval==0), 4-state base yields all-X (bval==0xF).
  mh->Set4State(i_idx, 0u, 0x4u);
  mh->Step();
  const auto bp_x = mh->Get4State(o_bp);
  const auto bm_x = mh->Get4State(o_bm);
  const auto lp_x = mh->Get4State(o_lp);
  EXPECT_EQ(bp_x.first, 0u);
  EXPECT_EQ(bp_x.second, 0u);
  EXPECT_EQ(bm_x.first, 0u);
  EXPECT_EQ(bm_x.second, 0u);
  EXPECT_EQ(lp_x.second, 0xFu);

  // 2. Partial OOB idx=1 with `-: 4` -> bits [1:-2]: bits 1..0 of 0xA5 (2'b01) at [3:2], 00 at
  // [1:0].
  mh->Set4State(i_idx, 1u, 0u);
  mh->Step();
  const auto bm_part = mh->Get4State(o_bm);
  EXPECT_EQ(bm_part.first, 0b0100u);
  EXPECT_EQ(bm_part.second, 0u);

  // 3. Partial OOB idx=6 with `+: 4`: bits 7..6 of 0xA5 (2'b10) at [1:0]; 2-state zero-pads,
  // 4-state X-pads.
  mh->Set4State(i_idx, 6u, 0u);
  mh->Step();
  const auto bp_oob = mh->Get4State(o_bp);
  const auto lp_oob = mh->Get4State(o_lp);
  EXPECT_EQ(bp_oob.first, 0b0010u);
  EXPECT_EQ(bp_oob.second, 0u);
  EXPECT_EQ(lp_oob.first & 0x3u, 0b10u);
  EXPECT_EQ(lp_oob.second, 0b1100u);
}

}  // namespace
