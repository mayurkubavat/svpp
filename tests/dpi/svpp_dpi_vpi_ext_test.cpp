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

}  // namespace
