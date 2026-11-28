#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/lang/preprocessor.hpp"
#include "svpp/lang/source.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

TEST(FuzzRegressionTest, PreprocessorUnterminatedDefineParamListDoesNotLoop) {
  const std::string inputs[] = {
      "`define BAD(x\n`endif\nmodule m; endmodule\n",
      "`define BAD2(a = 1\nmodule m; endmodule\n",
      "`define BAD3(123) body\nmodule m; endmodule\n",
      "`define BAD4(a, b\n",
  };

  for (const std::string& src : inputs) {
    svpp::lang::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("fuzz_unterm_define.sv", src);
    svpp::DiagnosticBag diags;
    svpp::lang::PreprocessOptions opts;
    opts.diagnostics = &diags;
    svpp::lang::Preprocessor pp(sm, opts);
    auto res = pp.PreprocessFiles({fid});
    EXPECT_TRUE(res.has_value());
    EXPECT_TRUE(diags.HasErrors());

    svpp::lang::SourceManager sm_failfast;
    const uint32_t fid2 = sm_failfast.AddBuffer("fuzz_unterm_define_ff.sv", src);
    svpp::lang::Preprocessor pp_ff(sm_failfast);
    auto res_ff = pp_ff.PreprocessFiles({fid2});
    EXPECT_FALSE(res_ff.has_value());
  }
}

TEST(FuzzRegressionTest, PreprocessorRecursiveAndExponentialMacroBombTerminates) {
  // 1. Direct branching self-recursion (`BOMB -> `BOMB `BOMB).
  {
    const std::string src = "`define BOMB `BOMB `BOMB\n`BOMB\n";
    svpp::lang::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("direct_bomb.sv", src);
    svpp::DiagnosticBag diags;
    svpp::lang::PreprocessOptions opts;
    opts.diagnostics = &diags;
    svpp::lang::Preprocessor pp(sm, opts);
    (void)pp.PreprocessFiles({fid});
    EXPECT_TRUE(diags.HasErrors());
  }

  // 2. Mutual branching recursion (`A -> `B `B`, `B -> `A `A`).
  {
    const std::string src = "`define A `B `B\n`define B `A `A\n`A\n";
    svpp::lang::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("mutual_bomb.sv", src);
    svpp::DiagnosticBag diags;
    svpp::lang::PreprocessOptions opts;
    opts.diagnostics = &diags;
    svpp::lang::Preprocessor pp(sm, opts);
    (void)pp.PreprocessFiles({fid});
    EXPECT_TRUE(diags.HasErrors());
  }

  // 3. Non-recursive DAG exponential expansion ("billion laughs" bomb).
  {
    std::string src = "`define M0 1\n";
    for (int i = 1; i <= 20; ++i) {
      src += "`define M" + std::to_string(i) + " `M" + std::to_string(i - 1) + " `M" +
             std::to_string(i - 1) + "\n";
    }
    src += "`M20\n";

    svpp::lang::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("dag_bomb.sv", src);
    svpp::DiagnosticBag diags;
    svpp::lang::PreprocessOptions opts;
    opts.max_macro_expansions = 1024;
    opts.diagnostics = &diags;
    svpp::lang::Preprocessor pp(sm, opts);
    (void)pp.PreprocessFiles({fid});
    EXPECT_TRUE(diags.HasErrors());
  }

  // 4. Function-like macro argument duplication size blowup.
  {
    const std::string src =
        "`define R(x) x x x x x x x x\n"
        "`define S(x) `R(`R(`R(`R(x))))\n"
        "`S(abcdefghij)\n";
    svpp::lang::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("size_bomb.sv", src);
    svpp::DiagnosticBag diags;
    svpp::lang::PreprocessOptions opts;
    opts.max_expanded_bytes = 4096;
    opts.diagnostics = &diags;
    svpp::lang::Preprocessor pp(sm, opts);
    (void)pp.PreprocessFiles({fid});
    EXPECT_TRUE(diags.HasErrors());
  }
}

TEST(FuzzRegressionTest, Logic4WordCountDoesNotOverflowOnLargeWidths) {
  EXPECT_EQ(svpp::WordCount(0u), 1u);
  EXPECT_EQ(svpp::WordCount(1u), 1u);
  EXPECT_EQ(svpp::WordCount(32u), 1u);
  EXPECT_EQ(svpp::WordCount(33u), 2u);
  EXPECT_EQ(svpp::WordCount(0xFFFF'FFE0u), 134'217'727u);
  EXPECT_EQ(svpp::WordCount(0xFFFF'FFFFu), 134'217'728u);
}

TEST(FuzzRegressionTest, LoadVcdRejectsNegativeZeroAndHugeSignalWidths) {
  const std::filesystem::path tmp =
      std::filesystem::temp_directory_path() /
      ("svpp_fuzz_vcd_reg_" + std::to_string(static_cast<long>(::getpid())) + ".vcd");
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << "$timescale 1ns $end\n"
        << "$scope module top $end\n"
        << "$var wire -1 ! neg_clk $end\n"
        << "$var wire 0 \" zero_sig $end\n"
        << "$var wire 4294967295 # max_sig $end\n"
        << "$var wire 1000000 $ huge_sig $end\n"
        << "$var wire 4 % valid_bus $end\n"
        << "$upscope $end\n"
        << "$enddefinitions $end\n"
        << "#0\n"
        << "1!\n"
        << "b10xz %\n"
        << "#10\n"
        << "b1100 %\n";
  }

  auto loaded = svpp::wavedb::WaveDb::LoadVcd(tmp, 4ULL * 1024ULL * 1024ULL);
  std::error_code ec;
  std::filesystem::remove(tmp, ec);

  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(loaded->Signals().size(), 1u);
  ASSERT_TRUE(loaded->FindSignal("top.valid_bus").has_value());
  EXPECT_FALSE(loaded->FindSignal("top.neg_clk").has_value());
  EXPECT_FALSE(loaded->FindSignal("top.zero_sig").has_value());
  EXPECT_FALSE(loaded->FindSignal("top.max_sig").has_value());
  EXPECT_FALSE(loaded->FindSignal("top.huge_sig").has_value());

  const auto pkt = loaded->InspectState(10, "*", 16);
  EXPECT_EQ(pkt.signals.size(), 1u);
  EXPECT_FALSE(pkt.ToJson(2048).empty());
}

}  // namespace
