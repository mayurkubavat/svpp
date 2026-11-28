/// @file svl_cli_test.cpp
/// @brief End-to-end subprocess CLI tests for `svl` v0.6.0:
///   - `-f` / `-F` filelists (with comments, `+incdir+`, `+define+`)
///   - `--stats-json`, `-sv_lib`, `--vpi`
///   - `svl inspect`, `svl cone`, `svl x-origin`, `svl wave-window`, `svl diff-traces`,
///     `svl diagnose`, `svl cosim`
///   - Real Python `@cocotb.test()` execution via `svl cocotb` (when host cocotb 2.1.0 exists)

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "svl/vpi/vpi.hpp"

namespace {

struct CmdOutput {
  int exit_code = -1;
  std::string output;
};

CmdOutput RunSvl(const std::vector<std::string>& args) {
  std::array<int, 2> fds{-1, -1};
  if (::pipe(fds.data()) != 0) {
    return {};
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(fds[0]);
    ::close(fds[1]);
    return {};
  }
  if (pid == 0) {
    ::close(fds[0]);
    (void)::dup2(fds[1], STDOUT_FILENO);
    (void)::dup2(fds[1], STDERR_FILENO);
    ::close(fds[1]);

    std::vector<std::string> storage;
    storage.reserve(args.size() + 1);
    storage.emplace_back(SVL_CLI_BIN_PATH);
    for (const auto& a : args) {
      storage.push_back(a);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& s : storage) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);
    ::execv(SVL_CLI_BIN_PATH, argv.data());
    ::_exit(127);
  }
  ::close(fds[1]);
  CmdOutput res;
  std::array<char, 1024> buf{};
  while (true) {
    const ssize_t n = ::read(fds[0], buf.data(), buf.size());
    if (n <= 0) {
      break;
    }
    res.output.append(buf.data(), static_cast<size_t>(n));
  }
  ::close(fds[0]);
  int status = 0;
  (void)::waitpid(pid, &status, 0);
  res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return res;
}

TEST(SvlCliTest, FilelistStatsJsonDpiAndVpiFlags) {
  const auto dir = std::filesystem::temp_directory_path() / "svl_cli_test_fl";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir / "inc");

  {
    std::ofstream h(dir / "inc" / "defs.svh");
    h << "`define VAL_FROM_HDR 8'h2A\n";
  }
  {
    std::ofstream sv(dir / "top.sv");
    sv << "`include \"defs.svh\"\n"
       << "module top;\n"
       << "  logic [7:0] x;\n"
       << "  initial begin x = `VAL_FROM_HDR + `ADD_VAL; $display(\"RES=%0d\", x); $finish; end\n"
       << "endmodule\n";
  }
  {
    std::ofstream fl(dir / "files.F");
    fl << "// Filelist with -F relative paths & comments\n"
       << "# hash comment\n"
       << "/* block comment */ +incdir+inc\n"
       << "+define+ADD_VAL=3\n"
       << "top.sv\n";
  }

  // 1. `-F` filelist + `--stats-json`
  const auto r1 = RunSvl({"-F", (dir / "files.F").string(), "--stats-json"});
  EXPECT_EQ(r1.exit_code, 0) << r1.output;
  EXPECT_NE(r1.output.find("\"schema\":\"svl.stats/1\""), std::string::npos) << r1.output;
  EXPECT_NE(r1.output.find("\"signals\":1"), std::string::npos) << r1.output;

  const auto r1_plain = RunSvl({"-F", (dir / "files.F").string()});
  EXPECT_EQ(r1_plain.exit_code, 0) << r1_plain.output;
  EXPECT_NE(r1_plain.output.find("RES=45"), std::string::npos) << r1_plain.output;

  // 2. Live `-sv_lib` DPI-C CLI execution
  {
    std::ofstream sv(dir / "dpi_cli.sv");
    sv << "module top;\n"
       << "  import \"DPI-C\" pure function int dpi_add_i32(input int a, input int b);\n"
       << "  initial begin $display(\"CLI_DPI=%0d\", dpi_add_i32(100, 23)); $finish; end\n"
       << "endmodule\n";
  }
  const auto r_dpi = RunSvl({"-sv_lib", SVL_DPI_SAMPLE_LIB_PATH, (dir / "dpi_cli.sv").string()});
  EXPECT_EQ(r_dpi.exit_code, 0) << r_dpi.output;
  EXPECT_NE(r_dpi.output.find("CLI_DPI=123"), std::string::npos) << r_dpi.output;

  // 3. Live `--vpi` plugin CLI execution
  {
    std::ofstream sv(dir / "vpi_cli.sv");
    sv << "module top;\n"
       << "  logic [7:0] cnt;\n"
       << "  initial begin cnt = 0; #5; cnt = 7; #5; $finish; end\n"
       << "endmodule\n";
  }
  const auto r_vpi = RunSvl({"--vpi", SVL_VPI_SAMPLE_PLUGIN_PATH, (dir / "vpi_cli.sv").string()});
  EXPECT_EQ(r_vpi.exit_code, 0) << r_vpi.output;
  EXPECT_NE(r_vpi.output.find("VPI_END changes=2 final=7"), std::string::npos) << r_vpi.output;

  std::filesystem::remove_all(dir);
}

TEST(SvlCliTest, EvidenceSubcommandsDiagnoseAndCosim) {
  const auto dir = std::filesystem::temp_directory_path() / "svl_cli_test_ev";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  const auto sv_path = dir / "xpipe.sv";
  {
    std::ofstream sv(sv_path);
    sv << "module xpipe;\n"
       << "  logic clk, rst_n;\n"
       << "  logic [7:0] s1, s2;\n"
       << "  initial begin clk = 0; rst_n = 0; end\n"
       << "  always #5 clk = ~clk;\n"
       << "  always @(posedge clk) begin\n"
       << "    if (!rst_n) s2 <= 8'h00;\n"
       << "    else begin s1 <= s1 + 8'h01; s2 <= s1; end\n"
       << "  end\n"
       << "  initial begin #12; rst_n = 1; #30; $finish; end\n"
       << "endmodule\n";
  }
  const auto sv_clean = dir / "xpipe_clean.sv";
  {
    std::ofstream sv(sv_clean);
    sv << "module xpipe;\n"
       << "  logic clk, rst_n;\n"
       << "  logic [7:0] s1, s2;\n"
       << "  initial begin clk = 0; rst_n = 0; end\n"
       << "  always #5 clk = ~clk;\n"
       << "  always @(posedge clk) begin\n"
       << "    if (!rst_n) begin s1 <= 8'h00; s2 <= 8'h00; end\n"
       << "    else begin s1 <= s1 + 8'h01; s2 <= s1; end\n"
       << "  end\n"
       << "  initial begin #12; rst_n = 1; #30; $finish; end\n"
       << "endmodule\n";
  }

  const auto r_insp = RunSvl({"inspect", sv_path.string(), "--query", "xpipe.*"});
  EXPECT_EQ(r_insp.exit_code, 0) << r_insp.output;
  EXPECT_NE(r_insp.output.find("\"kind\":\"inspect_state\""), std::string::npos);

  const auto r_cone = RunSvl({"cone", sv_path.string(), "--signal", "xpipe.s2"});
  EXPECT_EQ(r_cone.exit_code, 0) << r_cone.output;
  EXPECT_NE(r_cone.output.find("\"kind\":\"active_driver_cone\""), std::string::npos);

  const auto r_xo = RunSvl({"x-origin", sv_path.string(), "--signal", "xpipe.s2"});
  EXPECT_EQ(r_xo.exit_code, 0) << r_xo.output;
  EXPECT_NE(r_xo.output.find("\"x_origin_signal\":\"xpipe.s1\""), std::string::npos) << r_xo.output;

  const auto r_ww = RunSvl({"wave-window", sv_path.string(), "--start", "0", "--end", "40"});
  EXPECT_EQ(r_ww.exit_code, 0) << r_ww.output;
  EXPECT_NE(r_ww.output.find("\"kind\":\"query_wave_window\""), std::string::npos);

  const auto r_diff = RunSvl({"diff-traces", sv_clean.string(), sv_path.string()});
  EXPECT_EQ(r_diff.exit_code, 0) << r_diff.output;
  EXPECT_NE(r_diff.output.find("\"kind\":\"diff_traces\""), std::string::npos);
  EXPECT_NE(r_diff.output.find("\"first_divergence_time\":"), std::string::npos) << r_diff.output;

  const auto r_diag =
      RunSvl({"diagnose", sv_path.string(), "--signal", "xpipe.s2", "--ollama-port", "1"});
  EXPECT_EQ(r_diag.exit_code, 0) << r_diag.output;
  EXPECT_NE(r_diag.output.find("\"schema\":\"svl.diagnose/1\""), std::string::npos);

  const auto r_cosim = RunSvl({"cosim", sv_clean.string(), "--ref", sv_clean.string()});
  EXPECT_EQ(r_cosim.exit_code, 0) << r_cosim.output;
  EXPECT_NE(r_cosim.output.find("\"schema\":\"svl.cosim/1\""), std::string::npos);
  EXPECT_NE(r_cosim.output.find("\"equivalent\":true"), std::string::npos) << r_cosim.output;

  std::filesystem::remove_all(dir);
}

TEST(SvlCliTest, RealCocotbPythonEndToEnd) {
  if (!svl::vpi::DiscoverCocotbEnv().has_value()) {
    GTEST_SKIP() << "cocotb 2.1.0 not installed on host";
  }
  const auto cocotb_dir = std::filesystem::path(SVL_SOURCE_DIR) / "tests/fixtures/cocotb";
  const auto results_xml = std::filesystem::temp_directory_path() / "svl_cli_cocotb_results.xml";
  (void)::setenv("COCOTB_RESULTS_FILE", results_xml.c_str(), 1);
  const auto r =
      RunSvl({"cocotb", (cocotb_dir / "cocotb_counter.sv").string(), "--module",
              "test_cocotb_counter", "--pythonpath", cocotb_dir.string(), "--max-time", "500"});
  std::filesystem::remove(results_xml);
  EXPECT_EQ(r.exit_code, 0) << r.output;
  EXPECT_NE(r.output.find("SVL cocotb Clock+RisingEdge PASSED"), std::string::npos) << r.output;
  EXPECT_NE(r.output.find("PASS=1 FAIL=0"), std::string::npos) << r.output;
}

}  // namespace
