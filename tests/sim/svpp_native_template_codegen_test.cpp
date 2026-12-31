// =============================================================================
// tests/sim/svpp_native_template_codegen_test.cpp — Shared-Template Native
// C++20 Codegen O(1) Scaling & Bit-Exact 4-State/2-State Equivalence Tests
// =============================================================================

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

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
    static std::atomic<uint64_t> seq{0u};
    const auto stamp =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    dir = std::filesystem::temp_directory_path() /
          fmt::format("svpp_native_tmpl_{}_{}_{}_{}", tag, static_cast<long>(::getpid()), stamp,
                      seq.fetch_add(1u, std::memory_order_relaxed));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

std::filesystem::path NativeLibPath(const std::filesystem::path& dir, std::string_view base) {
#ifdef __APPLE__
  return dir / fmt::format("lib{}.dylib", base);
#else
  return dir / fmt::format("lib{}.so", base);
#endif
}

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

size_t CountSubstring(std::string_view hay, std::string_view needle) {
  if (needle.empty()) {
    return 0u;
  }
  size_t count = 0u;
  size_t pos = 0u;
  while ((pos = hay.find(needle, pos)) != std::string_view::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

std::string FormatAvalBvalBin(uint64_t aval, uint64_t bval, uint32_t width) {
  std::string out(width, '0');
  for (uint32_t i = 0u; i < width; ++i) {
    const uint32_t bit = width - 1u - i;
    const bool a = ((aval >> bit) & 1ULL) != 0ULL;
    const bool b = ((bval >> bit) & 1ULL) != 0ULL;
    if (!b) {
      out[i] = a ? '1' : '0';
    } else {
      out[i] = a ? 'x' : 'z';
    }
  }
  return out;
}

std::string FormatAvalBvalBin16(uint64_t aval, uint64_t bval) {
  return FormatAvalBvalBin(aval, bval, 16u);
}

// Emits a parameterized RTL tile (comb + FF + slice/concat/replicate/for/casez/arithmetic)
// instantiated `num_tiles` times in a generate array plus a 3-stage cascaded chain and fanout.
std::string MakeTileArrayModuleSv(uint32_t num_tiles, bool two_state) {
  const std::string ty = two_state ? "bit" : "logic";
  const std::string net = two_state ? "bit" : "wire";
  std::ostringstream oss;
  oss << "module tile #(parameter int SALT = 16'h00A5) (\n"
      << "  input  " << ty << "        clk,\n"
      << "  input  " << ty << "        rst,\n"
      << "  input  " << ty << " [3:0]  sel,\n"
      << "  input  " << ty << " [15:0] in_a,\n"
      << "  input  " << ty << " [15:0] in_b,\n"
      << "  output " << net << " [15:0] out_net,\n"
      << "  output " << ty << " [15:0] out_q\n"
      << ");\n"
      << "  " << ty << " [15:0] acc_q;\n"
      << "  " << ty << " [7:0]  hi_q;\n"
      << "  " << ty << " [7:0]  lo_q;\n"
      << "  " << ty << " [15:0] comb_y;\n"
      << "  " << ty << " [7:0]  hi_comb;\n"
      << "  " << ty << " [7:0]  lo_comb;\n"
      << "  " << ty << " [15:0] direct_y;\n"
      << "\n"
      << "  always_comb begin\n"
      << "    " << ty << " [15:0] tmp;\n"
      << "    " << ty << " [3:0]  nib;\n"
      << "    " << ty << " [15:0] mix;\n"
      << "    tmp = (in_a ^ in_b) + (acc_q & 16'h00FF) + 16'(SALT);\n"
      << "    nib = in_a[sel +: 4];\n"
      << "    mix = {2{nib, tmp[3:0]}};\n"
      << "    for (int k = 0; k < 4; k = k + 1) begin\n"
      << "      mix = mix ^ ({12'd0, tmp[k +: 4]} << k);\n"
      << "    end\n"
      << "    casez (sel)\n"
      << "      4'b1???: {hi_comb, lo_comb} = {tmp[7:0], tmp[15:8]} ^ mix;\n"
      << "      4'b01??: {hi_comb, lo_comb} = (tmp + mix) ^ 16'h5A3C;\n"
      << "      default: {hi_comb, lo_comb} = (tmp - mix) | {8'h00, hi_q ^ lo_q};\n"
      << "    endcase\n"
      << "    if (in_a[0]) begin\n"
      << "      comb_y = {hi_comb, lo_comb};\n"
      << "    end else begin\n"
      << "      comb_y = {lo_comb, hi_comb} ^ {hi_q, lo_q};\n"
      << "    end\n"
      << "  end\n"
      << "\n"
      << "  assign direct_y = comb_y ^ 16'h1357;\n"
      << "  assign out_net  = direct_y + acc_q;\n"
      << "  assign out_q    = acc_q ^ {hi_q, lo_q};\n"
      << "\n"
      << "  always_ff @(posedge clk) begin\n"
      << "    if (rst) begin\n"
      << "      acc_q <= 16'h0005;\n"
      << "      {hi_q, lo_q} <= 16'h1234;\n"
      << "    end else begin\n"
      << "      acc_q[7:0]   <= acc_q[7:0] + comb_y[7:0];\n"
      << "      acc_q[15:8]  <= acc_q[15:8] ^ direct_y[15:8];\n"
      << "      {hi_q, lo_q} <= direct_y + 16'h0011;\n"
      << "    end\n"
      << "  end\n"
      << "endmodule\n\n"
      << "module dut (\n"
      << "  input  " << ty << "        clk,\n"
      << "  input  " << ty << "        rst,\n"
      << "  input  " << ty << " [3:0]  sel,\n"
      << "  input  " << ty << " [15:0] in_a,\n"
      << "  input  " << ty << " [15:0] in_b,\n"
      << "  output " << ty << " [15:0] out_root_net,\n"
      << "  output " << ty << " [15:0] out_root_q,\n"
      << "  output " << ty << " [15:0] out_chain_net,\n"
      << "  output " << ty << " [15:0] out_chain_q,\n"
      << "  output " << ty << " [15:0] out_fan_a_net,\n"
      << "  output " << ty << " [15:0] out_fan_a_q,\n"
      << "  output " << ty << " [15:0] out_fan_b_net,\n"
      << "  output " << ty << " [15:0] out_fan_b_q\n"
      << ");\n"
      << "  " << net << " [15:0] s0_net, s1_net, s2_net;\n"
      << "  " << ty << " [15:0] s0_q, s1_q, s2_q;\n"
      << "  tile #(.SALT(16'h00A5)) s0(\n"
      << "    .clk(clk), .rst(rst), .sel(sel), .in_a(in_a), .in_b(in_b),\n"
      << "    .out_net(s0_net), .out_q(s0_q)\n"
      << "  );\n"
      << "  tile #(.SALT(16'h00A5)) s1(\n"
      << "    .clk(clk), .rst(rst), .sel(sel), .in_a(s0_net), .in_b(s0_q),\n"
      << "    .out_net(s1_net), .out_q(s1_q)\n"
      << "  );\n"
      << "  tile #(.SALT(16'h00A5)) s2(\n"
      << "    .clk(clk), .rst(rst), .sel(sel), .in_a(s1_net), .in_b(s1_q),\n"
      << "    .out_net(s2_net), .out_q(s2_q)\n"
      << "  );\n"
      << "  assign out_root_net  = s0_net;\n"
      << "  assign out_root_q    = s0_q;\n"
      << "  assign out_chain_net = s2_net;\n"
      << "  assign out_chain_q   = s2_q;\n"
      << "  genvar g;\n"
      << "  generate\n"
      << "    for (g = 0; g < " << num_tiles << "; g = g + 1) begin : t\n"
      << "      " << net << " [15:0] tn;\n"
      << "      " << ty << " [15:0] tq;\n"
      << "      if (g < " << (num_tiles / 2u) << ") begin : a\n"
      << "        tile #(.SALT(16'h00A5)) u(\n"
      << "          .clk(clk), .rst(rst), .sel(sel), .in_a(in_a), .in_b(s0_net),\n"
      << "          .out_net(tn), .out_q(tq)\n"
      << "        );\n"
      << "      end else begin : b\n"
      << "        tile #(.SALT(16'h00A5)) u(\n"
      << "          .clk(clk), .rst(rst), .sel(sel), .in_a(s0_q), .in_b(in_b),\n"
      << "          .out_net(tn), .out_q(tq)\n"
      << "        );\n"
      << "      end\n"
      << "      if (g == 0) begin : ta\n"
      << "        assign out_fan_a_net = tn;\n"
      << "        assign out_fan_a_q   = tq;\n"
      << "      end\n"
      << "      if (g == " << (num_tiles - 1u) << ") begin : tb\n"
      << "        assign out_fan_b_net = tn;\n"
      << "        assign out_fan_b_q   = tq;\n"
      << "      end\n"
      << "    end\n"
      << "  endgenerate\n"
      << "endmodule\n";
  return oss.str();
}

std::string MakeTileArrayTestbenchSv(uint32_t num_tiles, bool two_state) {
  const std::string ty = two_state ? "bit" : "logic";
  std::ostringstream oss;
  oss << MakeTileArrayModuleSv(num_tiles, two_state) << "\n"
      << "module tb_tile_array;\n"
      << "  " << ty << " clk = 0;\n"
      << "  " << ty << " rst = 1;\n"
      << "  " << ty << " [3:0]  sel = 4'd2;\n"
      << "  " << ty << " [15:0] in_a = 16'h0123;\n"
      << "  " << ty << " [15:0] in_b = 16'h4567;\n"
      << "  " << ty << " [15:0] out_root_net, out_root_q;\n"
      << "  " << ty << " [15:0] out_chain_net, out_chain_q;\n"
      << "  " << ty << " [15:0] out_fan_a_net, out_fan_a_q;\n"
      << "  " << ty << " [15:0] out_fan_b_net, out_fan_b_q;\n"
      << "  dut u_dut(\n"
      << "    .clk(clk), .rst(rst), .sel(sel), .in_a(in_a), .in_b(in_b),\n"
      << "    .out_root_net(out_root_net), .out_root_q(out_root_q),\n"
      << "    .out_chain_net(out_chain_net), .out_chain_q(out_chain_q),\n"
      << "    .out_fan_a_net(out_fan_a_net), .out_fan_a_q(out_fan_a_q),\n"
      << "    .out_fan_b_net(out_fan_b_net), .out_fan_b_q(out_fan_b_q)\n"
      << "  );\n"
      << "  initial begin\n"
      << "    #5 clk = 1; #5 clk = 0;\n"
      << "    $display(\"C0 %16b %16b %16b %16b %16b %16b %16b %16b\",\n"
      << "             out_root_net, out_root_q, out_chain_net, out_chain_q,\n"
      << "             out_fan_a_net, out_fan_a_q, out_fan_b_net, out_fan_b_q);\n"
      << "    rst = 0;\n"
      << "    for (int cyc = 1; cyc <= 6; cyc = cyc + 1) begin\n"
      << "      in_a = in_a + 16'h0317;\n"
      << "      in_b = in_b ^ 16'h1055;\n"
      << "      sel  = 4'((cyc * 3) & 15);\n"
      << "      #5 clk = 1; #5 clk = 0;\n"
      << "      $display(\"C%0d %16b %16b %16b %16b %16b %16b %16b %16b\", cyc,\n"
      << "               out_root_net, out_root_q, out_chain_net, out_chain_q,\n"
      << "               out_fan_a_net, out_fan_a_q, out_fan_b_net, out_fan_b_q);\n"
      << "    end\n";
  if (!two_state) {
    oss << "    in_a = 16'b1010_0101_0011_x101;\n"
        << "    in_b = 16'bzzzz_0000_0101_1010;\n"
        << "    sel  = 4'b01x0;\n"
        << "    #5;\n"
        << "    $display(\"CX %16b %16b %16b %16b %16b %16b %16b %16b\",\n"
        << "             out_root_net, out_root_q, out_chain_net, out_chain_q,\n"
        << "             out_fan_a_net, out_fan_a_q, out_fan_b_net, out_fan_b_q);\n"
        << "    #5 clk = 1; #5 clk = 0;\n"
        << "    $display(\"CXS %16b %16b %16b %16b %16b %16b %16b %16b\",\n"
        << "             out_root_net, out_root_q, out_chain_net, out_chain_q,\n"
        << "             out_fan_a_net, out_fan_a_q, out_fan_b_net, out_fan_b_q);\n";
  }
  oss << "    $finish;\n"
      << "  end\n"
      << "endmodule\n";
  return oss.str();
}

std::string DriveNativeTileArray(NativeModelHandle& mh, bool two_state) {
  auto find = [&](std::string_view suffix) -> uint32_t {
    const auto opt = mh.FindSignal(fmt::format("dut.{}", suffix));
    EXPECT_TRUE(opt.has_value()) << suffix;
    return opt.value_or(0u);
  };
  const uint32_t i_rst = find("rst");
  const uint32_t i_sel = find("sel");
  const uint32_t i_a = find("in_a");
  const uint32_t i_b = find("in_b");
  const uint32_t o_rn = find("out_root_net");
  const uint32_t o_rq = find("out_root_q");
  const uint32_t o_cn = find("out_chain_net");
  const uint32_t o_cq = find("out_chain_q");
  const uint32_t o_fan = find("out_fan_a_net");
  const uint32_t o_faq = find("out_fan_a_q");
  const uint32_t o_fbn = find("out_fan_b_net");
  const uint32_t o_fbq = find("out_fan_b_q");

  auto fmt_sig = [&](uint32_t idx) -> std::string {
    const auto [av, bv] = mh.Get4State(idx);
    return FormatAvalBvalBin16(av, two_state ? 0ULL : bv);
  };
  auto dump_row = [&](std::ostringstream& oss, std::string_view tag) {
    oss << tag << " " << fmt_sig(o_rn) << " " << fmt_sig(o_rq) << " " << fmt_sig(o_cn) << " "
        << fmt_sig(o_cq) << " " << fmt_sig(o_fan) << " " << fmt_sig(o_faq) << " " << fmt_sig(o_fbn)
        << " " << fmt_sig(o_fbq) << "\n";
  };

  uint16_t a = 0x0123u;
  uint16_t b = 0x4567u;
  uint16_t sel = 2u;
  mh.SetU64(i_rst, 1u);
  mh.SetU64(i_sel, sel);
  mh.SetU64(i_a, a);
  mh.SetU64(i_b, b);
  mh.Step();

  std::ostringstream oss;
  dump_row(oss, "C0");
  mh.SetU64(i_rst, 0u);
  for (int cyc = 1; cyc <= 6; ++cyc) {
    a = static_cast<uint16_t>(a + 0x0317u);
    b = static_cast<uint16_t>(b ^ 0x1055u);
    sel = static_cast<uint16_t>((cyc * 3) & 15);
    mh.SetU64(i_a, a);
    mh.SetU64(i_b, b);
    mh.SetU64(i_sel, sel);
    mh.Step();
    dump_row(oss, fmt::format("C{}", cyc));
  }
  if (!two_state) {
    // 16'b1010_0101_0011_x101 -> aval = 0xA53D, bval = 0x0008 (bit 3 is X=(1,1))
    // 16'bzzzz_0000_0101_1010 -> aval = 0x005A, bval = 0xF000 (bits [15:12] are Z=(0,1))
    // 4'b01x0                 -> aval = 0x6,    bval = 0x2    (bit 1 is X=(1,1))
    mh.Set4State(i_a, 0xA53Du, 0x0008u);
    mh.Set4State(i_b, 0x005Au, 0xF000u);
    mh.Set4State(i_sel, 0x6u, 0x2u);
    mh.Eval();
    dump_row(oss, "CX");
    mh.Step();
    dump_row(oss, "CXS");
  }
  return oss.str();
}

TEST(SvppNativeTemplateCodegenTest, O1SharedTemplateFunctionCountAndCompactCodeSize8Vs256Tiles) {
  ScopedTempDir tmp("scaling");

  for (const bool two_state : {false, true}) {
    const auto mode = two_state ? NativeCodegenMode::kFused2State : NativeCodegenMode::kFused4State;
    const std::string tag = two_state ? "2s" : "4s";

    auto d8 = CompileString("tile8.sv", MakeTileArrayModuleSv(8u, two_state));
    ASSERT_TRUE(d8.has_value()) << d8.error().Format();
    auto d256 = CompileString("tile256.sv", MakeTileArrayModuleSv(256u, two_state));
    ASSERT_TRUE(d256.has_value()) << d256.error().Format();

    if (two_state) {
      EXPECT_TRUE(CanSpecializeDesignTwoState(*d8));
      EXPECT_TRUE(CanSpecializeDesignTwoState(*d256));
    } else {
      EXPECT_FALSE(CanSpecializeDesignTwoState(*d8));
      EXPECT_FALSE(CanSpecializeDesignTwoState(*d256));
    }

    ASSERT_GE(d8->process_templates.size(), 4u);
    EXPECT_EQ(d256->process_templates.size(), d8->process_templates.size());

    auto a8 = EmitNativeFusedModel(*d8, tmp.dir / ("m8_" + tag),
                                   {.mode = mode, .model_prefix = "tile8_" + tag});
    ASSERT_TRUE(a8.has_value()) << a8.error().Format();
    auto a256 = EmitNativeFusedModel(*d256, tmp.dir / ("m256_" + tag),
                                     {.mode = mode, .model_prefix = "tile256_" + tag});
    ASSERT_TRUE(a256.has_value()) << a256.error().Format();

    const std::string src8 = ReadTextFile(a8->source_path);
    const std::string src256 = ReadTextFile(a256->source_path);

    // Strictly 1 shared `eval_tmpl_<T>` function per ProcessTemplate regardless of N=8 vs N=256.
    const size_t fn_cnt_8 = CountSubstring(src8, "static void eval_tmpl_");
    const size_t fn_cnt_256 = CountSubstring(src256, "static void eval_tmpl_");
    EXPECT_EQ(fn_cnt_8, d8->process_templates.size());
    EXPECT_EQ(fn_cnt_256, d256->process_templates.size());
    EXPECT_EQ(fn_cnt_256, fn_cnt_8);

    // Compact slot tables present for both sizes.
    EXPECT_GE(CountSubstring(src256, "static constexpr uint32_t kTmplInstSlots_"), fn_cnt_256);

    // Total generated C++ source grows sublinearly (< 5x for 32x tile count increase).
    const double total_ratio =
        static_cast<double>(src256.size()) / static_cast<double>(std::max<size_t>(1u, src8.size()));
    EXPECT_LT(total_ratio, 5.0) << "mode=" << tag << " src8=" << src8.size()
                                << " src256=" << src256.size() << " ratio=" << total_ratio;

    // Executable code body after slot tables is O(1) across 8 vs 256 tiles.
    const size_t exec_pos_8 = src8.find("static void eval_comb_pass(");
    const size_t exec_pos_256 = src256.find("static void eval_comb_pass(");
    ASSERT_NE(exec_pos_8, std::string::npos);
    ASSERT_NE(exec_pos_256, std::string::npos);
    const size_t dispatch_bytes_8 = src8.size() - exec_pos_8;
    const size_t dispatch_bytes_256 = src256.size() - exec_pos_256;
    const double dispatch_ratio =
        static_cast<double>(dispatch_bytes_256) /
        static_cast<double>(std::max<size_t>(1u, dispatch_bytes_8));
    EXPECT_LT(dispatch_ratio, 1.25)
        << "mode=" << tag << " dispatch8=" << dispatch_bytes_8
        << " dispatch256=" << dispatch_bytes_256;

    std::cout << "[svpp_native_template_codegen_test] mode=" << tag
              << " templates=" << fn_cnt_256 << " src8=" << src8.size()
              << "B src256=" << src256.size() << "B ratio=" << total_ratio
              << "x dispatch_ratio=" << dispatch_ratio << "x\n";
  }
}

TEST(SvppNativeTemplateCodegenTest, BitExact4StateAnd2StateEquivalenceAcross256Tiles) {
  ScopedTempDir tmp("parity256");

  for (const bool two_state : {false, true}) {
    const auto mode = two_state ? NativeCodegenMode::kFused2State : NativeCodegenMode::kFused4State;
    const std::string tag = two_state ? "2s" : "4s";

    // 1. Reference execution via Kernel (kCpuScalar and kCpuParallel with 4 threads).
    auto tb_des = CompileString("tb256_" + tag + ".sv", MakeTileArrayTestbenchSv(256u, two_state));
    ASSERT_TRUE(tb_des.has_value()) << tb_des.error().Format();

    Kernel k_scalar(*tb_des, {.backend = BackendKind::kCpuScalar});
    auto r_scalar = k_scalar.Run();
    ASSERT_TRUE(r_scalar.has_value()) << r_scalar.error().Format();

    Kernel k_par(*tb_des, {.backend = BackendKind::kCpuParallel, .threads = 4u});
    auto r_par = k_par.Run();
    ASSERT_TRUE(r_par.has_value()) << r_par.error().Format();
    EXPECT_EQ(r_par->stdout_text, r_scalar->stdout_text) << "mode=" << tag;

    // 2. Native shared-template C++20 compilation & execution.
    auto dut_des = CompileString("dut256_" + tag + ".sv", MakeTileArrayModuleSv(256u, two_state));
    ASSERT_TRUE(dut_des.has_value()) << dut_des.error().Format();

    const std::string pfx = "tile256_exec_" + tag;
    auto art = EmitNativeFusedModel(*dut_des, tmp.dir / ("emit_" + tag),
                                    {.mode = mode, .model_prefix = pfx});
    ASSERT_TRUE(art.has_value()) << art.error().Format();
    EXPECT_EQ(art->proved_two_state, two_state);

    const auto t0 = std::chrono::steady_clock::now();
    auto lib = CompileNativeEmbedLibrary(*art, NativeLibPath(tmp.dir, pfx));
    ASSERT_TRUE(lib.has_value()) << lib.error().Format();
    const auto compile_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();

    auto mh = NativeModelHandle::Load(*lib, pfx);
    ASSERT_TRUE(mh.has_value()) << mh.error().Format();
    EXPECT_EQ(mh->IsTwoState(), two_state);

    const std::string native_out = DriveNativeTileArray(*mh, two_state);
    EXPECT_EQ(native_out, r_scalar->stdout_text) << "mode=" << tag;
    EXPECT_EQ(native_out, r_par->stdout_text) << "mode=" << tag;

    // Verify all tiles across both fanout halves executed identically to their taps.
    const auto tap_a_q = mh->FindSignal("dut.out_fan_a_q");
    const auto mid_a_q = mh->FindSignal("dut.t[127].tq");
    const auto mid_b_q = mh->FindSignal("dut.t[128].tq");
    const auto tap_b_q = mh->FindSignal("dut.out_fan_b_q");
    ASSERT_TRUE(tap_a_q.has_value());
    ASSERT_TRUE(mid_a_q.has_value());
    ASSERT_TRUE(mid_b_q.has_value());
    ASSERT_TRUE(tap_b_q.has_value());
    EXPECT_EQ(mh->Get4State(*mid_a_q), mh->Get4State(*tap_a_q));
    EXPECT_EQ(mh->Get4State(*mid_b_q), mh->Get4State(*tap_b_q));

    std::cout << "[svpp_native_template_codegen_test] 256-tile mode=" << tag
              << " compile_ms=" << compile_ms << "ms signals=" << mh->SignalCount()
              << " bit_exact=PASS\n";
  }
}

TEST(SvppNativeTemplateCodegenTest, MixedSharedTemplateAndInlineFallbackPreservesOrderAndSemantics) {
  ScopedTempDir tmp("mixed_fallback");

  constexpr std::string_view kMixedDut = R"sv(
module leaf_unit(
  input  logic        clk,
  input  logic        rst,
  input  logic [7:0]  x,
  output logic [7:0]  y,
  output logic [7:0]  q
);
  always_comb y = {x[3:0], x[7:4]} + (q & 8'h0F);
  always_ff @(posedge clk) begin
    if (rst) q <= 8'h03;
    else     q <= q + y;
  end
endmodule

module mixed_top(
  input  logic        clk,
  input  logic        rst,
  input  logic [7:0]  a,
  input  logic [7:0]  b,
  output logic [15:0] combined_y,
  output logic [15:0] combined_q
);
  logic [7:0] y0, q0, y1, q1, y2, q2, y3, q3;
  leaf_unit u0(.clk(clk), .rst(rst), .x(a),  .y(y0), .q(q0));
  leaf_unit u1(.clk(clk), .rst(rst), .x(b),  .y(y1), .q(q1));
  leaf_unit u2(.clk(clk), .rst(rst), .x(y0), .y(y2), .q(q2));
  leaf_unit u3(.clk(clk), .rst(rst), .x(y1), .y(y3), .q(q3));
  always_comb begin
    combined_y = {y0 ^ y2, y1 + y3};
    combined_q = {q0 + q2, q1 ^ q3};
  end
endmodule
)sv";

  constexpr std::string_view kMixedTbSuffix = R"sv(
module tb_mixed;
  logic clk = 0;
  logic rst = 1;
  logic [7:0] a = 8'h12;
  logic [7:0] b = 8'h34;
  logic [15:0] combined_y, combined_q;
  mixed_top u_top(.clk(clk), .rst(rst), .a(a), .b(b),
                  .combined_y(combined_y), .combined_q(combined_q));
  initial begin
    #5 clk = 1; #5 clk = 0;
    $display("C0 %04h %04h", combined_y, combined_q);
    rst = 0;
    for (int i = 1; i <= 5; i = i + 1) begin
      a = a + 8'h19;
      b = b ^ 8'h2B;
      #5 clk = 1; #5 clk = 0;
      $display("C%0d %04h %04h", i, combined_y, combined_q);
    end
    $finish;
  end
endmodule
)sv";

  auto tb_des = CompileString("tb_mixed.sv", std::string(kMixedDut) + std::string(kMixedTbSuffix));
  ASSERT_TRUE(tb_des.has_value()) << tb_des.error().Format();
  Kernel k_ref(*tb_des, {.backend = BackendKind::kCpuScalar});
  auto r_ref = k_ref.Run();
  ASSERT_TRUE(r_ref.has_value()) << r_ref.error().Format();

  auto dut_des = CompileString("mixed_dut.sv", std::string(kMixedDut));
  ASSERT_TRUE(dut_des.has_value()) << dut_des.error().Format();
  auto art = EmitNativeFusedModel(*dut_des, tmp.dir / "m_mixed",
                                  {.mode = NativeCodegenMode::kFused4State,
                                   .model_prefix = "mixed_top_m"});
  ASSERT_TRUE(art.has_value()) << art.error().Format();

  const std::string src = ReadTextFile(art->source_path);
  EXPECT_GE(CountSubstring(src, "static void eval_tmpl_"), 2u);

  auto lib = CompileNativeEmbedLibrary(*art, NativeLibPath(tmp.dir, "mixed_top_m"));
  ASSERT_TRUE(lib.has_value()) << lib.error().Format();
  auto mh = NativeModelHandle::Load(*lib, "mixed_top_m");
  ASSERT_TRUE(mh.has_value()) << mh.error().Format();

  const uint32_t i_rst = *mh->FindSignal("mixed_top.rst");
  const uint32_t i_a = *mh->FindSignal("mixed_top.a");
  const uint32_t i_b = *mh->FindSignal("mixed_top.b");
  const uint32_t o_y = *mh->FindSignal("mixed_top.combined_y");
  const uint32_t o_q = *mh->FindSignal("mixed_top.combined_q");

  uint8_t a = 0x12u;
  uint8_t b = 0x34u;
  mh->SetU64(i_rst, 1u);
  mh->SetU64(i_a, a);
  mh->SetU64(i_b, b);
  mh->Step();

  std::ostringstream oss;
  oss << fmt::format("C0 {:04x} {:04x}\n", mh->GetU64(o_y) & 0xFFFFu, mh->GetU64(o_q) & 0xFFFFu);
  mh->SetU64(i_rst, 0u);
  for (int i = 1; i <= 5; ++i) {
    a = static_cast<uint8_t>(a + 0x19u);
    b = static_cast<uint8_t>(b ^ 0x2Bu);
    mh->SetU64(i_a, a);
    mh->SetU64(i_b, b);
    mh->Step();
    oss << fmt::format("C{} {:04x} {:04x}\n", i, mh->GetU64(o_y) & 0xFFFFu,
                       mh->GetU64(o_q) & 0xFFFFu);
  }
  EXPECT_EQ(oss.str(), r_ref->stdout_text);
}

TEST(SvppNativeTemplateCodegenTest, TwoStateUnsizedFillLiteralsAndCaseContextMatchesScalar) {
  ScopedTempDir tmp("unsized_fill_case");

  constexpr std::string_view kDutSv = R"sv(
module fill_case_dut(
  input  bit        [7:0]  x,
  input  bit signed [3:0]  s,
  input  bit        [63:0] w64,
  output bit               y_weq_z,
  output bit               y_wneq_z,
  output bit               y_weq_x,
  output bit               y_ceq_1,
  output bit               y_cneq_1,
  output bit               y_ceq_x,
  output bit               y_cneq_x,
  output bit               y_ceq_z,
  output bit               y_eq_1,
  output bit               y_casez_z,
  output bit               y_casex_x,
  output bit               y_case_1,
  output bit               y64_weq_z,
  output bit               y64_ceq_1,
  output bit               y64_ceq_x,
  output bit        [3:0]  c_u8_s4,
  output bit        [3:0]  c_mix_u,
  output bit        [3:0]  c_all_s,
  output bit        [3:0]  c_mix_f
);
  assign y_weq_z  = (x ==? 'z);
  assign y_wneq_z = (x !=? 'z);
  assign y_weq_x  = (x ==? 'x);
  assign y_ceq_1  = (x === '1);
  assign y_cneq_1 = (x !== '1);
  assign y_ceq_x  = (x === 'x);
  assign y_cneq_x = (x !== 'x);
  assign y_ceq_z  = (x === 'z);
  assign y_eq_1   = (x ==  '1);
  assign y64_weq_z = (w64 ==? 'z);
  assign y64_ceq_1 = (w64 === '1);
  assign y64_ceq_x = (w64 === 'x);

  always_comb begin
    casez (x)
      'z:      y_casez_z = 1'b1;
      default: y_casez_z = 1'b0;
    endcase
    casex (x)
      'x:      y_casex_x = 1'b1;
      default: y_casex_x = 1'b0;
    endcase
    case (x)
      '1:      y_case_1 = 1'b1;
      default: y_case_1 = 1'b0;
    endcase
    case (s)
      8'hFF:    c_u8_s4 = 4'd1;
      4'sb1111: c_u8_s4 = 4'd2;
      default:  c_u8_s4 = 4'd3;
    endcase
    case (s)
      8'h00:         c_mix_u = 4'd1;
      8'sb1111_1111: c_mix_u = 4'd2;
      default:       c_mix_u = 4'd3;
    endcase
    case (s)
      8'sd0:         c_all_s = 4'd1;
      8'sb1111_1111: c_all_s = 4'd2;
      default:       c_all_s = 4'd3;
    endcase
    case (s)
      8'h00:   c_mix_f = 4'd1;
      '1:      c_mix_f = 4'd2;
      default: c_mix_f = 4'd3;
    endcase
  end
endmodule
)sv";

  constexpr std::string_view kTbSuffix = R"sv(
module tb_fill_case;
  bit        [7:0]  x;
  bit signed [3:0]  s;
  bit        [63:0] w64;
  bit y_weq_z, y_wneq_z, y_weq_x, y_ceq_1, y_cneq_1, y_ceq_x, y_cneq_x, y_ceq_z, y_eq_1;
  bit y_casez_z, y_casex_x, y_case_1, y64_weq_z, y64_ceq_1, y64_ceq_x;
  bit [3:0] c_u8_s4, c_mix_u, c_all_s, c_mix_f;
  fill_case_dut u(
    .x(x), .s(s), .w64(w64),
    .y_weq_z(y_weq_z), .y_wneq_z(y_wneq_z), .y_weq_x(y_weq_x),
    .y_ceq_1(y_ceq_1), .y_cneq_1(y_cneq_1), .y_ceq_x(y_ceq_x), .y_cneq_x(y_cneq_x),
    .y_ceq_z(y_ceq_z), .y_eq_1(y_eq_1),
    .y_casez_z(y_casez_z), .y_casex_x(y_casex_x), .y_case_1(y_case_1),
    .y64_weq_z(y64_weq_z), .y64_ceq_1(y64_ceq_1), .y64_ceq_x(y64_ceq_x),
    .c_u8_s4(c_u8_s4), .c_mix_u(c_mix_u), .c_all_s(c_all_s), .c_mix_f(c_mix_f)
  );
  task automatic show(int id);
    $display("V%0d %b%b%b%b%b%b%b%b%b%b%b%b%b%b%b %0d%0d%0d%0d", id,
             y_weq_z, y_wneq_z, y_weq_x, y_ceq_1, y_cneq_1, y_ceq_x, y_cneq_x, y_ceq_z, y_eq_1,
             y_casez_z, y_casex_x, y_case_1, y64_weq_z, y64_ceq_1, y64_ceq_x,
             c_u8_s4, c_mix_u, c_all_s, c_mix_f);
  endtask
  initial begin
    x = 8'h02; s = 4'sb1111; w64 = 64'h0000_0000_0000_0002; #1; show(0);
    x = 8'hFF; s = 4'sb0000; w64 = 64'hFFFF_FFFF_FFFF_FFFF; #1; show(1);
    x = 8'h00; s = 4'sb0111; w64 = 64'h0000_0000_0000_0000; #1; show(2);
    x = 8'h5A; s = 4'sb1000; w64 = 64'h8000_0000_0000_0001; #1; show(3);
    $finish;
  end
endmodule
)sv";

  auto tb_des = CompileString("tb_fill_case.sv", std::string(kDutSv) + std::string(kTbSuffix));
  ASSERT_TRUE(tb_des.has_value()) << tb_des.error().Format();
  Kernel k_ref(*tb_des, {.backend = BackendKind::kCpuScalar});
  auto r_ref = k_ref.Run();
  ASSERT_TRUE(r_ref.has_value()) << r_ref.error().Format();

  auto dut_des = CompileString("fill_case_dut.sv", std::string(kDutSv));
  ASSERT_TRUE(dut_des.has_value()) << dut_des.error().Format();
  EXPECT_TRUE(CanSpecializeDesignTwoState(*dut_des));

  struct Vec {
    uint8_t x;
    uint8_t s;
    uint64_t w64;
  };
  const Vec vecs[4] = {
      {0x02u, 0xFu, 0x0000'0000'0000'0002ULL},
      {0xFFu, 0x0u, 0xFFFF'FFFF'FFFF'FFFFULL},
      {0x00u, 0x7u, 0x0000'0000'0000'0000ULL},
      {0x5Au, 0x8u, 0x8000'0000'0000'0001ULL},
  };

  for (const bool two_state : {true, false}) {
    const std::string tag = two_state ? "2s" : "4s";
    const std::string pfx = "fill_case_" + tag;
    auto art = EmitNativeFusedModel(
        *dut_des, tmp.dir / ("m_" + tag),
        {.mode = two_state ? NativeCodegenMode::kFused2State : NativeCodegenMode::kFused4State,
         .model_prefix = pfx});
    ASSERT_TRUE(art.has_value()) << art.error().Format();
    auto lib = CompileNativeEmbedLibrary(*art, NativeLibPath(tmp.dir, pfx));
    ASSERT_TRUE(lib.has_value()) << lib.error().Format();
    auto mh = NativeModelHandle::Load(*lib, pfx);
    ASSERT_TRUE(mh.has_value()) << mh.error().Format();

    auto sig = [&](std::string_view n) -> uint32_t {
      const auto opt = mh->FindSignal(fmt::format("fill_case_dut.{}", n));
      EXPECT_TRUE(opt.has_value()) << n;
      return opt.value_or(0u);
    };
    const uint32_t ix = sig("x");
    const uint32_t is = sig("s");
    const uint32_t iw64 = sig("w64");
    const std::array<uint32_t, 15> bits = {
        sig("y_weq_z"),   sig("y_wneq_z"),  sig("y_weq_x"),  sig("y_ceq_1"),   sig("y_cneq_1"),
        sig("y_ceq_x"),   sig("y_cneq_x"),  sig("y_ceq_z"),  sig("y_eq_1"),    sig("y_casez_z"),
        sig("y_casex_x"), sig("y_case_1"),  sig("y64_weq_z"), sig("y64_ceq_1"), sig("y64_ceq_x"),
    };
    const uint32_t c0 = sig("c_u8_s4");
    const uint32_t c1 = sig("c_mix_u");
    const uint32_t c2 = sig("c_all_s");
    const uint32_t c3 = sig("c_mix_f");

    std::ostringstream oss;
    for (int i = 0; i < 4; ++i) {
      mh->SetU64(ix, vecs[i].x);
      mh->SetU64(is, vecs[i].s);
      mh->SetU64(iw64, vecs[i].w64);
      mh->Eval();
      oss << "V" << i << " ";
      for (uint32_t b : bits) {
        oss << (mh->GetU64(b) & 1ULL);
      }
      oss << " " << (mh->GetU64(c0) & 0xFu) << (mh->GetU64(c1) & 0xFu) << (mh->GetU64(c2) & 0xFu)
          << (mh->GetU64(c3) & 0xFu) << "\n";
      if (i == 0) {
        EXPECT_EQ(mh->GetU64(bits[0]) & 1ULL, 1ULL) << "mode=" << tag << " (x ==? 'z)";
        EXPECT_EQ(mh->GetU64(bits[1]) & 1ULL, 0ULL) << "mode=" << tag << " (x !=? 'z)";
        EXPECT_EQ(mh->GetU64(bits[5]) & 1ULL, 0ULL) << "mode=" << tag << " (x === 'x)";
        EXPECT_EQ(mh->GetU64(bits[9]) & 1ULL, 1ULL) << "mode=" << tag << " casez 'z";
        EXPECT_EQ(mh->GetU64(bits[12]) & 1ULL, 1ULL) << "mode=" << tag << " (w64 ==? 'z)";
        EXPECT_EQ(mh->GetU64(c0) & 0xFu, 2u) << "mode=" << tag;
        EXPECT_EQ(mh->GetU64(c1) & 0xFu, 3u) << "mode=" << tag;
        EXPECT_EQ(mh->GetU64(c2) & 0xFu, 2u) << "mode=" << tag;
        EXPECT_EQ(mh->GetU64(c3) & 0xFu, 3u) << "mode=" << tag;
      } else if (i == 1) {
        EXPECT_EQ(mh->GetU64(bits[3]) & 1ULL, 1ULL) << "mode=" << tag << " (x === '1)";
        EXPECT_EQ(mh->GetU64(bits[11]) & 1ULL, 1ULL) << "mode=" << tag << " case '1";
        EXPECT_EQ(mh->GetU64(bits[13]) & 1ULL, 1ULL) << "mode=" << tag << " (w64 === '1)";
      }
    }
    EXPECT_EQ(oss.str(), r_ref->stdout_text) << "mode=" << tag;
  }
}

TEST(SvppNativeTemplateCodegenTest, SingleDriverTri0Tri1NetNotCollapsedToWireCopyAndMatchesScalar) {
  ScopedTempDir tmp("tri_net");

  constexpr std::string_view kTriDutSv = R"sv(
module tri_net_dut(
  input  logic       en,
  input  logic [7:0] d,
  output logic [7:0] y_t0m,
  output logic [7:0] y_t1m,
  output logic [7:0] y_t0c,
  output logic [7:0] y_t1c,
  output logic [7:0] y_wc
);
  tri0 [7:0] t0_mux;
  tri1 [7:0] t1_mux;
  tri0 [7:0] t0_copy;
  tri1 [7:0] t1_copy;
  wire [7:0] w_copy;

  assign t0_mux  = en ? d : 8'bz;
  assign t1_mux  = en ? d : 8'bz;
  assign t0_copy = d;
  assign t1_copy = d;
  assign w_copy  = d;

  assign y_t0m = t0_mux;
  assign y_t1m = t1_mux;
  assign y_t0c = t0_copy;
  assign y_t1c = t1_copy;
  assign y_wc  = w_copy;
endmodule
)sv";

  constexpr std::string_view kTriTbSuffix = R"sv(
module tb_tri_net;
  logic       en;
  logic [7:0] d;
  logic [7:0] y_t0m, y_t1m, y_t0c, y_t1c, y_wc;
  tri_net_dut u(.en(en), .d(d), .y_t0m(y_t0m), .y_t1m(y_t1m),
                .y_t0c(y_t0c), .y_t1c(y_t1c), .y_wc(y_wc));
  initial begin
    en = 1'b0; d = 8'hA5;          #1; $display("T0 %8b %8b %8b %8b %8b", y_t0m, y_t1m, y_t0c, y_t1c, y_wc);
    en = 1'b1; d = 8'hA5;          #1; $display("T1 %8b %8b %8b %8b %8b", y_t0m, y_t1m, y_t0c, y_t1c, y_wc);
    en = 1'b1; d = 8'b10z0_xz1z;   #1; $display("T2 %8b %8b %8b %8b %8b", y_t0m, y_t1m, y_t0c, y_t1c, y_wc);
    en = 1'b1; d = 8'bzzzz_zzzz;   #1; $display("T3 %8b %8b %8b %8b %8b", y_t0m, y_t1m, y_t0c, y_t1c, y_wc);
    $finish;
  end
endmodule
)sv";

  auto tb_des = CompileString("tb_tri_net.sv", std::string(kTriDutSv) + std::string(kTriTbSuffix));
  ASSERT_TRUE(tb_des.has_value()) << tb_des.error().Format();
  Kernel k_ref(*tb_des, {.backend = BackendKind::kCpuScalar});
  auto r_ref = k_ref.Run();
  ASSERT_TRUE(r_ref.has_value()) << r_ref.error().Format();

  auto dut_des = CompileString("tri_net_dut.sv", std::string(kTriDutSv));
  ASSERT_TRUE(dut_des.has_value()) << dut_des.error().Format();
  EXPECT_FALSE(CanSpecializeDesignTwoState(*dut_des));

  auto art = EmitNativeFusedModel(*dut_des, tmp.dir / "m_tri",
                                  {.mode = NativeCodegenMode::kFused4State,
                                   .model_prefix = "tri_net_m"});
  ASSERT_TRUE(art.has_value()) << art.error().Format();

  const std::string src = ReadTextFile(art->source_path);
  EXPECT_NE(src.find("v_resolve_tri0("), std::string::npos);
  EXPECT_NE(src.find("v_resolve_tri1("), std::string::npos);

  auto lib = CompileNativeEmbedLibrary(*art, NativeLibPath(tmp.dir, "tri_net_m"));
  ASSERT_TRUE(lib.has_value()) << lib.error().Format();
  auto mh = NativeModelHandle::Load(*lib, "tri_net_m");
  ASSERT_TRUE(mh.has_value()) << mh.error().Format();

  auto sig = [&](std::string_view n) -> uint32_t {
    const auto opt = mh->FindSignal(fmt::format("tri_net_dut.{}", n));
    EXPECT_TRUE(opt.has_value()) << n;
    return opt.value_or(0u);
  };

  // Verify `t0_copy` and `t1_copy` were not collapsed into `kWireCopies` as plain wire copies.
  const uint32_t t0c_id = sig("t0_copy");
  const uint32_t t1c_id = sig("t1_copy");
  if (const size_t wc_pos = src.find("kWireCopies["); wc_pos != std::string::npos) {
    const size_t wc_end = src.find("};", wc_pos);
    ASSERT_NE(wc_end, std::string::npos);
    const std::string_view wc_tbl(src.data() + wc_pos, wc_end - wc_pos);
    EXPECT_EQ(wc_tbl.find(fmt::format("{{{},", t0c_id)), std::string_view::npos);
    EXPECT_EQ(wc_tbl.find(fmt::format("{{{},", t1c_id)), std::string_view::npos);
  }

  const uint32_t i_en = sig("en");
  const uint32_t i_d = sig("d");
  const uint32_t o_t0m = sig("y_t0m");
  const uint32_t o_t1m = sig("y_t1m");
  const uint32_t o_t0c = sig("y_t0c");
  const uint32_t o_t1c = sig("y_t1c");
  const uint32_t o_wc = sig("y_wc");

  auto fmt8 = [&](uint32_t id) {
    const auto [av, bv] = mh->Get4State(id);
    return FormatAvalBvalBin(av, bv, 8u);
  };

  struct Stimulus {
    uint64_t en_a;
    uint64_t d_a;
    uint64_t d_b;
  };
  const Stimulus stim[4] = {
      {0ULL, 0xA5ULL, 0x00ULL},
      {1ULL, 0xA5ULL, 0x00ULL},
      {1ULL, 0x8AULL, 0x2DULL},  // 8'b10z0_xz1z
      {1ULL, 0x00ULL, 0xFFULL},  // 8'bzzzz_zzzz
  };

  std::ostringstream oss;
  for (int i = 0; i < 4; ++i) {
    mh->Set4State(i_en, stim[i].en_a, 0ULL);
    mh->Set4State(i_d, stim[i].d_a, stim[i].d_b);
    mh->Eval();
    oss << "T" << i << " " << fmt8(o_t0m) << " " << fmt8(o_t1m) << " " << fmt8(o_t0c) << " "
        << fmt8(o_t1c) << " " << fmt8(o_wc) << "\n";
  }
  EXPECT_EQ(oss.str(), r_ref->stdout_text);
}

}  // namespace
