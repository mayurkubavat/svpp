/// @file svpp_dpi_vpi_ext_test.cpp
/// @brief DPI-C & VPI extension regression suite:
///   - Default libc `dlsym(RTLD_DEFAULT)` fallback (`getenv`, `atoi`, `strlen`)
///   - CLI `has_dpi_imports` auto-attach without `-sv_lib`
///   - `dpi_fixed_dims` purity guard (fixed vs open vs packed vs queue/assoc)
///   - Output-side lazy allocation & writeback for uninitialized static/local/class-field
///     and `kFixedArrayRef` 1D/2D fixed-array DPI outputs
///   - Thin IEEE 1800-2023 Annex M `sv_vpi_user.h` + CLI `VpiSession` attach for `-sv_lib`

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "svpp/dpi/dpi.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"

namespace {

const bool kRetainVpiForDpiTests = []() {
  svpp::vpi::RetainVpiAbiSymbols();
  return true;
}();

void SetTestEnv(const char* name, const char* val) {
#ifdef _WIN32
  (void)::_putenv_s(name, val);
#else
  (void)::setenv(name, val, 1);
#endif
}

void UnsetTestEnv(const char* name) {
#ifdef _WIN32
  (void)::_putenv_s(name, "");
#else
  (void)::unsetenv(name);
#endif
}

TEST(SvppDpiVpiExtTest, LibcRtldDefaultFallbackWithoutSvLib) {
  SetTestEnv("SVPP_DPI_EXT_ENV_TEST", "hello_libc_42");
  UnsetTestEnv("SVPP_DPI_EXT_ENV_MISSING");

  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function string getenv(input string name);
      import "DPI-C" function int atoi(input string s);
      import "DPI-C" function longint unsigned strlen(input string s);

      string val, miss;
      int parsed;
      longint unsigned len;

      initial begin
        val = getenv("SVPP_DPI_EXT_ENV_TEST");
        miss = getenv("SVPP_DPI_EXT_ENV_MISSING");
        parsed = atoi("12345");
        len = strlen(val);
        $display("LIBC val=%s miss_len=%0d atoi=%0d len=%0d", val, miss.len(), parsed, len);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_libc_fallback.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  // Intentionally do NOT call `dpi.LoadLibrary(...)` — must resolve via RTLD_DEFAULT.
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  UnsetTestEnv("SVPP_DPI_EXT_ENV_TEST");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("LIBC val=hello_libc_42 miss_len=0 atoi=12345 len=13"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppDpiVpiExtTest, MissingDpiSymbolStillReportsCleanError) {
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function int svpp_nonexistent_dpi_symbol_xyz(input int x);
      int r;
      initial begin
        r = svpp_nonexistent_dpi_symbol_xyz(7);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_missing_sym.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_FALSE(res.has_value());
  EXPECT_NE(res.error().Format().find("svpp_nonexistent_dpi_symbol_xyz"), std::string::npos)
      << res.error().Format();
}

TEST(SvppDpiVpiExtTest, DpiFixedDimsPurityGuardMetadataAndRuntime) {
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function void c_fill_fixed1d(output int a[4]);
      import "DPI-C" function void c_fill_fixed2d(output int m[2][3]);
      import "DPI-C" function int c_sum_open1d(input int oa[]);
      import "DPI-C" function int c_xor_packed32(input bit [3:0][7:0] a, input logic [31:0] b);

      function void sv_non_dpi_containers(input int q[$], input int aa[string], input int mo[][4]);
      endfunction

      int arr[4];
      bit [3:0][7:0] pk;
      logic [31:0] lv;
      int sum_v, xor_v;

      initial begin
        c_fill_fixed1d(arr);
        sum_v = c_sum_open1d(arr);
        pk = 32'hA5A5_00FF;
        lv = 32'h00FF_A5A5;
        xor_v = c_xor_packed32(pk, lv);
        $display("PURITY sum=%0d xor=%08h", sum_v, xor_v);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_fixed_dims_purity.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const svpp::ir::SimSubprogram* sub_fix1 = nullptr;
  const svpp::ir::SimSubprogram* sub_fix2 = nullptr;
  const svpp::ir::SimSubprogram* sub_open = nullptr;
  const svpp::ir::SimSubprogram* sub_pack = nullptr;
  const svpp::ir::SimSubprogram* sub_cont = nullptr;
  for (const auto& s : design->subprograms) {
    if (s.dpi_c_name == "c_fill_fixed1d") sub_fix1 = &s;
    if (s.dpi_c_name == "c_fill_fixed2d") sub_fix2 = &s;
    if (s.dpi_c_name == "c_sum_open1d") sub_open = &s;
    if (s.dpi_c_name == "c_xor_packed32") sub_pack = &s;
    if (s.full_path.ends_with(".sv_non_dpi_containers")) sub_cont = &s;
  }
  ASSERT_NE(sub_fix1, nullptr);
  ASSERT_EQ(sub_fix1->args.size(), 1u);
  EXPECT_FALSE(sub_fix1->args[0].is_open_array);
  ASSERT_EQ(sub_fix1->args[0].dpi_fixed_dims.size(), 1u);
  EXPECT_EQ(sub_fix1->args[0].dpi_fixed_dims[0].count, 4u);

  ASSERT_NE(sub_fix2, nullptr);
  ASSERT_EQ(sub_fix2->args.size(), 1u);
  EXPECT_FALSE(sub_fix2->args[0].is_open_array);
  ASSERT_EQ(sub_fix2->args[0].dpi_fixed_dims.size(), 2u);
  EXPECT_EQ(sub_fix2->args[0].dpi_fixed_dims[0].count, 2u);
  EXPECT_EQ(sub_fix2->args[0].dpi_fixed_dims[1].count, 3u);

  ASSERT_NE(sub_open, nullptr);
  ASSERT_EQ(sub_open->args.size(), 1u);
  EXPECT_TRUE(sub_open->args[0].is_open_array);
  EXPECT_TRUE(sub_open->args[0].dpi_fixed_dims.empty());

  ASSERT_NE(sub_pack, nullptr);
  ASSERT_EQ(sub_pack->args.size(), 2u);
  EXPECT_FALSE(sub_pack->args[0].is_open_array);
  EXPECT_TRUE(sub_pack->args[0].dpi_fixed_dims.empty());
  EXPECT_FALSE(sub_pack->args[1].is_open_array);
  EXPECT_TRUE(sub_pack->args[1].dpi_fixed_dims.empty());

  ASSERT_NE(sub_cont, nullptr);
  ASSERT_EQ(sub_cont->args.size(), 3u);
  // Queue and associative array must neither populate dpi_fixed_dims nor pretend to be open arrays.
  EXPECT_FALSE(sub_cont->args[0].is_open_array);
  EXPECT_TRUE(sub_cont->args[0].dpi_fixed_dims.empty());
  EXPECT_FALSE(sub_cont->args[1].is_open_array);
  EXPECT_TRUE(sub_cont->args[1].dpi_fixed_dims.empty());
  // Mixed open + fixed `mo[][4]` is an open array with empty dpi_fixed_dims.
  EXPECT_TRUE(sub_cont->args[2].is_open_array);
  EXPECT_TRUE(sub_cont->args[2].dpi_fixed_dims.empty());

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_VPI_EXT_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("PURITY sum=110 xor=a55aa55a"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppDpiVpiExtTest, UninitializedStaticLocalClassAndRefFixedArrayOutputs) {
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function void c_fill_fixed1d(output int a[4]);
      import "DPI-C" function void c_fill_fixed2d(output int m[2][3]);
      import "DPI-C" function void c_scale_fixed1d(inout int a[4], input int mult);
      import "DPI-C" function void c_fill_fixed4s(output logic [7:0] a[3]);

      class holder_c;
        int f1[4];
        int f2[2][3];
        int da[];
      endclass

      function automatic void test_static_and_local();
        static int s1[4];
        static int s2[2][3];
        int l1[4];
        int l2[2][3];
        logic [7:0] l4[3];
        c_fill_fixed1d(s1);
        c_fill_fixed2d(s2);
        c_fill_fixed1d(l1);
        c_fill_fixed2d(l2);
        c_fill_fixed4s(l4);
        $display("STATIC1=%0d,%0d,%0d,%0d", s1[0], s1[1], s1[2], s1[3]);
        $display("STATIC2=%0d,%0d,%0d|%0d,%0d,%0d",
                 s2[0][0], s2[0][1], s2[0][2], s2[1][0], s2[1][1], s2[1][2]);
        $display("LOCAL1=%0d,%0d,%0d,%0d", l1[0], l1[1], l1[2], l1[3]);
        $display("LOCAL2=%0d,%0d,%0d|%0d,%0d,%0d",
                 l2[0][0], l2[0][1], l2[0][2], l2[1][0], l2[1][1], l2[1][2]);
        $display("LOCAL4=%b,%b,%b", l4[0], l4[1], l4[2]);
      endfunction

      function automatic void fill_via_ref(ref int r[4]);
        c_fill_fixed1d(r);
        c_scale_fixed1d(r, 2);
      endfunction

      int mod_arr[4];

      initial begin
        automatic holder_c h = new();
        int auto_for_ref[4];
        test_static_and_local();

        c_fill_fixed1d(h.f1);
        c_fill_fixed2d(h.f2);
        c_fill_fixed1d(h.da);
        $display("CLS1=%0d,%0d,%0d,%0d", h.f1[0], h.f1[1], h.f1[2], h.f1[3]);
        $display("CLS2=%0d,%0d,%0d|%0d,%0d,%0d",
                 h.f2[0][0], h.f2[0][1], h.f2[0][2], h.f2[1][0], h.f2[1][1], h.f2[1][2]);
        $display("CLS_DA=%0d,%0d,%0d,%0d", h.da[0], h.da[1], h.da[2], h.da[3]);

        fill_via_ref(mod_arr);
        fill_via_ref(auto_for_ref);
        $display("REF_MOD=%0d,%0d,%0d,%0d", mod_arr[0], mod_arr[1], mod_arr[2], mod_arr[3]);
        $display("REF_LOC=%0d,%0d,%0d,%0d",
                 auto_for_ref[0], auto_for_ref[1], auto_for_ref[2], auto_for_ref[3]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_fixed_out_lazy.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_VPI_EXT_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("STATIC1=11,22,33,44"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("STATIC2=101,102,103|201,202,203"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("LOCAL1=11,22,33,44"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("LOCAL2=101,102,103|201,202,203"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("LOCAL4=10100101,11xx00zz,00111100"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("CLS1=11,22,33,44"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("CLS2=101,102,103|201,202,203"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("CLS_DA=11,22,33,44"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("REF_MOD=22,44,66,88"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("REF_LOC=22,44,66,88"), std::string::npos) << res->stdout_text;
}

TEST(SvppDpiVpiExtTest, SvVpiUserHeaderMacrosValid) {
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function int c_check_sv_vpi_macros();
      int ok;
      initial begin
        ok = c_check_sv_vpi_macros();
        $display("SV_VPI_MACROS=%0d", ok);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_sv_vpi_macros.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_VPI_EXT_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("SV_VPI_MACROS=1"), std::string::npos) << res->stdout_text;
}

#if !defined(_WIN32) && defined(SVPP_CLI_BIN_PATH)

TEST(SvppDpiVpiExtTest, CliAutoAttachesDpiForLibcImportsWithoutSvLib) {
  SetTestEnv("SVPP_CLI_LIBC_ENV", "cli_auto_dpi_99");
  const auto tmp_sv = std::filesystem::temp_directory_path() /
                      ("svpp_cli_libc_dpi_" + std::to_string(::getpid()) + ".sv");
  {
    std::ofstream ofs(tmp_sv);
    ASSERT_TRUE(ofs.good());
    ofs << R"sv(
      module top;
        import "DPI-C" function string getenv(input string name);
        import "DPI-C" function int atoi(input string s);
        import "DPI-C" function longint unsigned strlen(input string s);

        string s;
        int n;
        longint unsigned l;
        initial begin
          s = getenv("SVPP_CLI_LIBC_ENV");
          n = atoi("777");
          l = strlen(s);
          $display("CLI_LIBC s=%s n=%0d l=%0d", s, n, l);
          $finish;
        end
      endmodule
    )sv";
  }

  const std::string cmd =
      std::string("'") + SVPP_CLI_BIN_PATH + "' '" + tmp_sv.string() + "' 2>&1";
  FILE* pipe = ::popen(cmd.c_str(), "r");
  ASSERT_NE(pipe, nullptr);
  std::string output;
  std::array<char, 256> buf{};
  while (const size_t n = std::fread(buf.data(), 1, buf.size(), pipe)) {
    output.append(buf.data(), n);
  }
  const int raw_rc = ::pclose(pipe);
  std::error_code ec;
  std::filesystem::remove(tmp_sv, ec);
  UnsetTestEnv("SVPP_CLI_LIBC_ENV");

  ASSERT_TRUE(WIFEXITED(raw_rc)) << output;
  EXPECT_EQ(WEXITSTATUS(raw_rc), 0) << output;
  EXPECT_NE(output.find("CLI_LIBC s=cli_auto_dpi_99 n=777 l=15"), std::string::npos) << output;
}

TEST(SvppDpiVpiExtTest, CliSvLibAttachesVpiSessionForVpiCalls) {
  const auto tmp_sv = std::filesystem::temp_directory_path() /
                      ("svpp_cli_svlib_vpi_" + std::to_string(::getpid()) + ".sv");
  {
    std::ofstream ofs(tmp_sv);
    ASSERT_TRUE(ofs.good());
    ofs << R"sv(
      module top;
        import "DPI-C" function int c_vpi_probe_and_bump(input string path, input int delta);

        logic [31:0] dut_reg;
        int rc;
        initial begin
          dut_reg = 32'd25;
          #1;
          rc = c_vpi_probe_and_bump("top.dut_reg", 17);
          #1;
          $display("CLI_SVLIB_VPI rc=%0d reg=%0d", rc, dut_reg);
          $finish;
        end
      endmodule
    )sv";
  }

  // Note: passes ONLY `-sv_lib` (no `--vpi`/`-loadvpi`) — VpiSession must still be active.
  const std::string cmd = std::string("'") + SVPP_CLI_BIN_PATH + "' -sv_lib '" +
                          SVPP_DPI_VPI_EXT_LIB_PATH + "' '" + tmp_sv.string() + "' 2>&1";
  FILE* pipe = ::popen(cmd.c_str(), "r");
  ASSERT_NE(pipe, nullptr);
  std::string output;
  std::array<char, 256> buf{};
  while (const size_t n = std::fread(buf.data(), 1, buf.size(), pipe)) {
    output.append(buf.data(), n);
  }
  const int raw_rc = ::pclose(pipe);
  std::error_code ec;
  std::filesystem::remove(tmp_sv, ec);

  ASSERT_TRUE(WIFEXITED(raw_rc)) << output;
  EXPECT_EQ(WEXITSTATUS(raw_rc), 0) << output;
  EXPECT_NE(output.find("CLI_SVLIB_VPI rc=42 reg=42"), std::string::npos) << output;
  EXPECT_NE(output.find("VPI_FROM_SV_LIB top.dut_reg=42"), std::string::npos) << output;
}

#endif

TEST(SvppDpiVpiExtTest, FixedArrayFlatFastPathTypes2DAndWakeup) {
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function int c_fixed_byte_ops(
          input byte in_b[4], output byte out_b[4], inout byte io_b[4],
          input byte unsigned in_ub[2], output byte unsigned out_ub[2]);
      import "DPI-C" function int c_fixed_short_long_ops(
          input shortint in_s[3], output shortint out_s[3], inout shortint io_s[3],
          input longint in_l[2], output longint out_l[2], inout longint io_l[2]);
      import "DPI-C" function void c_fixed_bitvec_ops(
          input bit [63:0] in64[2], output bit [63:0] out64[2],
          inout bit [127:0] io128[2]);
      import "DPI-C" function int c_fixed_logic32_ops(
          input logic [31:0] in_lv[3], output logic [31:0] out_lv[3],
          inout logic [31:0] io_lv[3]);
      import "DPI-C" function real c_fixed_real_ops(
          input real in_r[3], output real out_r[3], inout real io_r[3]);
      import "DPI-C" function int c_fixed_mat2x4_ops(
          input int in_m[2][4], output int out_m[2][4], inout int io_m[2][4]);
      import "DPI-C" function void c_fixed_wakeup_write(output int out_arr[4], input int base);

      byte b_in[4], b_out[4], b_io[4];
      byte unsigned ub_in[2], ub_out[2];
      shortint s_in[3], s_out[3], s_io[3];
      longint l_in[2], l_out[2], l_io[2];
      bit [63:0] bv64_in[2], bv64_out[2];
      bit [127:0] bv128_io[2];
      logic [31:0] lv_in[3], lv_out[3], lv_io[3];
      real r_in[3], r_out[3], r_io[3];
      int mat_in[2][4], mat_out[2][4], mat_io[2][4];
      int wake_arr[4];
      int wake_sum;
      int wake_hits;

      always @(*) begin
        wake_sum = wake_arr[0] + wake_arr[1] + wake_arr[2] + wake_arr[3];
        wake_hits = wake_hits + 1;
      end

      function automatic void test_auto_packed_and_2d();
        byte ab_in[4], ab_out[4], ab_io[4];
        byte unsigned aub_in[2], aub_out[2];
        int am_in[2][4], am_out[2][4], am_io[2][4];
        int bsum, msum;
        ab_in = '{-10, 20, -30, 40};
        ab_io = '{1, 2, 3, 4};
        aub_in = '{200, 250};
        bsum = c_fixed_byte_ops(ab_in, ab_out, ab_io, aub_in, aub_out);
        for (int r = 0; r < 2; r = r + 1)
          for (int c = 0; c < 4; c = c + 1) begin
            am_in[r][c] = r * 10 + c + 1;
            am_io[r][c] = 5;
          end
        msum = c_fixed_mat2x4_ops(am_in, am_out, am_io);
        $display("AUTO_B sum=%0d out=%0d,%0d,%0d,%0d io=%0d,%0d,%0d,%0d ub=%0d,%0d",
                 bsum, ab_out[0], ab_out[1], ab_out[2], ab_out[3],
                 ab_io[0], ab_io[1], ab_io[2], ab_io[3], aub_out[0], aub_out[1]);
        $display("AUTO_M sum=%0d out=%0d,%0d|%0d,%0d io=%0d,%0d",
                 msum, am_out[0][0], am_out[0][3], am_out[1][0], am_out[1][3],
                 am_io[0][2], am_io[1][3]);
      endfunction

      initial begin
        int bsum, ssum, lv_ok, msum;
        real rsum;
        wake_hits = 0;
        b_in = '{-5, 12, -120, 100};
        b_io = '{10, -2, 20, -50};
        ub_in = '{240, 15};
        bsum = c_fixed_byte_ops(b_in, b_out, b_io, ub_in, ub_out);

        s_in = '{-300, 1000, -50};
        s_io = '{100, 200, 300};
        l_in[0] = 64'h1122_3344_5566_7788;
        l_in[1] = -64'sd1000000000000;
        l_io[0] = 64'sd10;
        l_io[1] = 64'sd250000000000;
        ssum = c_fixed_short_long_ops(s_in, s_out, s_io, l_in, l_out, l_io);

        bv64_in[0] = 64'hDEAD_BEEF_0123_4567;
        bv64_in[1] = 64'h0000_FFFF_AAAA_5555;
        bv128_io[0] = 128'h0001_0002_0003_0004_0005_0006_0007_0008;
        bv128_io[1] = 128'h1000_0000_2000_0000_3000_0000_4000_0000;
        c_fixed_bitvec_ops(bv64_in, bv64_out, bv128_io);

        lv_in[0] = 32'h1234_5678;
        lv_in[1] = 32'hxxxx_zzzz;
        lv_in[2] = 32'ha5a5_00xx;
        lv_io[0] = 32'hxxxx_zzzz;
        lv_io[1] = 32'h0;
        lv_io[2] = 32'h0;
        lv_ok = c_fixed_logic32_ops(lv_in, lv_out, lv_io);

        r_in[0] = 1.5; r_in[1] = -2.0; r_in[2] = 4.5;
        r_io[0] = 0.5; r_io[1] = 1.5; r_io[2] = 2.5;
        rsum = c_fixed_real_ops(r_in, r_out, r_io);

        for (int r = 0; r < 2; r = r + 1)
          for (int c = 0; c < 4; c = c + 1) begin
            mat_in[r][c] = (r + 1) * 10 + c;
            mat_io[r][c] = 100;
          end
        msum = c_fixed_mat2x4_ops(mat_in, mat_out, mat_io);

        test_auto_packed_and_2d();

        #1;
        c_fixed_wakeup_write(wake_arr, 10);
        #1;
        c_fixed_wakeup_write(wake_arr, 100);
        #1;

        $display("BYTE sum=%0d out=%0d,%0d,%0d,%0d io=%0d,%0d,%0d,%0d ub=%0d,%0d",
                 bsum, b_out[0], b_out[1], b_out[2], b_out[3],
                 b_io[0], b_io[1], b_io[2], b_io[3], ub_out[0], ub_out[1]);
        $display("SHORT sum=%0d out=%0d,%0d,%0d io=%0d,%0d,%0d",
                 ssum, s_out[0], s_out[1], s_out[2], s_io[0], s_io[1], s_io[2]);
        $display("LONG out0=%016h io1=%0d", l_out[0], l_io[1]);
        $display("BV64 out0=%016h out1=%016h", bv64_out[0], bv64_out[1]);
        $display("BV128 io0=%032h", bv128_io[0]);
        $display("LV ok=%0d out=%h,%h,%h io=%h,%h,%h",
                 lv_ok, lv_out[0], lv_out[1], lv_out[2], lv_io[0], lv_io[1], lv_io[2]);
        $display("REAL sum=%0.2f out=%0.2f,%0.2f,%0.2f io=%0.2f,%0.2f,%0.2f",
                 rsum, r_out[0], r_out[1], r_out[2], r_io[0], r_io[1], r_io[2]);
        $display("MAT2X4 sum=%0d out=%0d,%0d|%0d,%0d io=%0d,%0d",
                 msum, mat_out[0][0], mat_out[0][3], mat_out[1][0], mat_out[1][3],
                 mat_io[0][2], mat_io[1][3]);
        $display("WAKE sum=%0d hits_ge_2=%0d", wake_sum, (wake_hits >= 2) ? 1 : 0);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_fixed_fastpath_all.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_VPI_EXT_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const std::string& out = res->stdout_text;
  EXPECT_NE(out.find("BYTE sum=-13 out=5,-12,120,-100 io=5,10,-100,50 ub=245,5"),
            std::string::npos) << out;
  EXPECT_NE(out.find("SHORT sum=650 out=-600,2000,-100 io=400,-800,350"), std::string::npos)
      << out;
  EXPECT_NE(out.find("LONG out0=1020304050607080 io1=-750000000000"), std::string::npos) << out;
  EXPECT_NE(out.find("BV64 out0=84f7e4b5a486e0c2 out1=5a5aa5a50f0ff0f0"), std::string::npos)
      << out;
  EXPECT_NE(out.find("BV128 io0=00010012ff03ff0400fa00f900070009"), std::string::npos) << out;
  EXPECT_NE(out.find("LV ok=1 out=cafebabe,zzzzxxxx,55aa00xx io=zzzzxxxx,12345678,zzzzzzzz"),
            std::string::npos) << out;
  EXPECT_NE(out.find("REAL sum=4.00 out=3.75,-5.00,11.25 io=1.75,2.75,3.75"), std::string::npos)
      << out;
  EXPECT_NE(out.find("MAT2X4 sum=132 out=101,104|201,204 io=112,123"), std::string::npos) << out;
  EXPECT_NE(out.find("AUTO_B sum=20 out=10,-20,30,-40 io=-9,22,-27,44 ub=205,240"),
            std::string::npos) << out;
  EXPECT_NE(out.find("AUTO_M sum=60 out=101,104|201,204 io=8,19"), std::string::npos) << out;
  EXPECT_NE(out.find("WAKE sum=460 hits_ge_2=1"), std::string::npos) << out;
}

TEST(SvppDpiVpiExtTest, FrontendExprResolveMemoContextIsolation) {
  constexpr std::string_view kSv = R"sv(
    package pkg_alpha;
      typedef struct packed { logic [15:0] hi; logic [15:0] lo; } pkt_t;
      pkt_t shared_pkt = '{hi: 16'hAAAA, lo: 16'h1111};
    endpackage

    package pkg_beta;
      typedef struct packed { logic [7:0] a; logic [7:0] b; } pkt_t;
      pkt_t shared_pkt = '{a: 8'hBB, b: 8'h22};
    endpackage

    module scope_one(output logic [15:0] out_v);
      pkg_alpha::pkt_t pkt;
      always_comb begin
        pkt = '{hi: 16'h1234, lo: 16'h5678};
        out_v = pkt.hi ^ pkt.lo;
      end
    endmodule

    module scope_two(output logic [7:0] out_v);
      pkg_beta::pkt_t pkt;
      always_comb begin
        pkt = '{a: 8'hF0, b: 8'h0F};
        out_v = pkt.a | pkt.b;
      end
    endmodule

    class cls_left;
      pkg_alpha::pkt_t pkt;
      function logic [15:0] read_it();
        return pkt.hi;
      endfunction
    endclass

    class cls_right;
      pkg_beta::pkt_t pkt;
      function logic [7:0] read_it();
        return pkt.b;
      endfunction
    endclass

    typedef struct packed { logic [15:0] c; } inner_wide_t;
    typedef struct packed { inner_wide_t b; } outer_wide_t;
    typedef struct packed { logic [7:0] c; } inner_narrow_t;
    typedef struct packed { inner_narrow_t b; } outer_narrow_t;

    module top;
      logic [15:0] s1;
      logic [7:0] s2;
      scope_one u1(.out_v(s1));
      scope_two u2(.out_v(s2));

      function automatic int const_loop_sum(input int n);
        int acc;
        acc = 0;
        for (int i = 1; i <= n; i = i + 1) begin
          acc = acc + i;
        end
        return acc;
      endfunction

      localparam int LP_SUM5 = const_loop_sum(5);
      localparam int LP_SUM7 = const_loop_sum(7);

      function automatic int check_shadow_and_imports();
        localparam int K = 10;
        pkg_alpha::pkt_t pkt;
        outer_wide_t a;
        outer_narrow_t x;
        int acc;
        pkt = '{hi: 16'h1000, lo: 16'h0001};
        acc = pkt.hi + K;
        begin
          localparam int K = 20;
          pkg_beta::pkt_t pkt;
          pkt = '{a: 8'h33, b: 8'h44};
          acc = acc + pkt.a + pkt.b + K;
        end
        // Outer `pkt` MUST remain `pkg_alpha::pkt_t` and `K` MUST remain 10 after block exit.
        acc = acc + pkt.lo + K;
        begin
          import pkg_alpha::*;
          acc = acc + shared_pkt.lo;
        end
        begin
          import pkg_beta::*;
          acc = acc + shared_pkt.b;
        end
        // Distinct roots sharing identical `.b.c` member tail with different widths.
        a.b.c = 16'h0100;
        x.b.c = 8'h05;
        acc = acc + a.b.c + x.b.c;
        return acc;
      endfunction

      initial begin
        automatic cls_left cl = new();
        automatic cls_right cr = new();
        int sh;
        cl.pkt = '{hi: 16'hABCD, lo: 16'h0001};
        cr.pkt = '{a: 8'h12, b: 8'h34};
        sh = check_shadow_and_imports();
        #1;
        $display("MEMO s1=%04h s2=%02h cl=%04h cr=%02h sh=%0h lp=%0d,%0d",
                 s1, s2, cl.read_it(), cr.read_it(), sh, LP_SUM5, LP_SUM7);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("expr_resolve_memo_iso.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // Expected:
  //   s1 = 16'h1234 ^ 16'h5678 = 16'h444c
  //   s2 = 8'hF0 | 8'h0F = 8'hff
  //   cl = 16'habcd, cr = 8'h34
  //   sh = 0x1000 + 10 + 0x33 + 0x44 + 20 + 0x0001 + 10 + 0x1111 + 0x22 + 0x0100 + 0x05
  //      = 0x21ab + 40 (0x28) + 0x105 = 0x22d8
  //   lp = 15, 28
  EXPECT_NE(res->stdout_text.find("MEMO s1=444c s2=ff cl=abcd cr=34 sh=22d8 lp=15,28"),
            std::string::npos)
      << res->stdout_text;
}

}  // namespace
