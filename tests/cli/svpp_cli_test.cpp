/// @file svpp_cli_test.cpp
/// @brief End-to-end subprocess CLI tests for `svl` v0.6.0:
///   - `-f` / `-F` filelists (with comments, `+incdir+`, `+define+`)
///   - `--stats-json`, `-sv_lib`, `--vpi`
///   - `svl inspect`, `svl cone`, `svl x-origin`, `svl wave-window`, `svl diff-traces`,
///     `svl diagnose`, `svl cosim`
///   - Real Python `@cocotb.test()` execution via `svl cocotb` (when host cocotb 2.1.0 exists)

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>
#include <yyjson.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "svpp/vpi/vpi.hpp"

namespace {

struct CmdOutput {
  int exit_code = -1;
  std::string output;
};

CmdOutput RunSvpp(const std::vector<std::string>& args) {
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
    storage.emplace_back(SVPP_CLI_BIN_PATH);
    for (const auto& a : args) {
      storage.push_back(a);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& s : storage) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);
    ::execv(SVPP_CLI_BIN_PATH, argv.data());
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

TEST(SvppCliTest, RunVerdictsAgreeWithExitAndJunit) {
  const auto dir =
      std::filesystem::temp_directory_path() / ("svpp_cli_verdict_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const auto source = dir / "tb.sv";
  const auto report = dir / "result.xml";
  auto check = [&](const char* body, std::vector<std::string> args, const char* verdict, int code,
                   const char* stop_reason) {
    SCOPED_TRACE(body);
    std::ofstream(source) << "module tb;\ninitial begin\n" << body << "\nend\nendmodule\n";
    std::filesystem::remove(report);
    args.insert(args.end(), {"--json", "--junit", report.string(), source.string()});
    const auto run = RunSvpp(args);
    EXPECT_EQ(run.exit_code, code) << run.output;
    yyjson_doc* doc = yyjson_read(run.output.data(), run.output.size(), 0);
    ASSERT_NE(doc, nullptr) << run.output;
    yyjson_val* root = yyjson_doc_get_root(doc);
    if (code == 5) {
      EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "schema")), "svpp.error/1");
      EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "code")), "E_TIME_LIMIT");
    } else {
      EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "schema")), "svpp.run/1");
      EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "status")), "ok");
    }
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "verdict")), verdict);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "stop_reason")), stop_reason);
    if (std::string_view(body).starts_with("assert (0)")) {
      EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "assertions_failed")), 1u);
      auto* first = yyjson_obj_get(root, "first_assertion_failure");
      EXPECT_TRUE(yyjson_is_uint(yyjson_obj_get(first, "time")));
      EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(first, "time")), 0u);
      EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(first, "line")), 3u);
      EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(first, "file")), source.c_str());
    }
    yyjson_doc_free(doc);
    std::ifstream input(report);
    ASSERT_TRUE(input);
    const std::string xml{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    EXPECT_EQ(xml.find("<failure ") != std::string::npos, std::string_view(verdict) == "fail");
    EXPECT_EQ(xml.find("<skipped ") != std::string::npos,
              std::string_view(verdict) == "incomplete");
  };
  check("assert (1); $finish;", {}, "pass", 0, "finished");
  check("assert (1);", {}, "pass", 0, "event_exhausted");
  check("assert (0); $finish;", {}, "fail", 2, "finished");
  const auto plain = RunSvpp({source.string()});
  EXPECT_EQ(plain.exit_code, 2);
  EXPECT_NE(plain.output.find("tb.sv:3"), std::string::npos) << plain.output;
  EXPECT_NE(plain.output.find("assertion failed at t=0"), std::string::npos) << plain.output;
  check("$error(\"error\"); $finish;", {}, "fail", 2, "finished");
  check("$fatal(1, \"fatal\");", {}, "fail", 2, "finished");
  check(R"($display("--- UVM Report Summary ---"); $display("UVM_ERROR : 1"); $finish;)", {},
        "fail", 2, "finished");
  check("#10; $finish;", {"--max-time", "5"}, "incomplete", 0, "time_limit");
  check("#10; $finish;", {"--max-time", "5", "--strict-time-limit"}, "incomplete", 5, "time_limit");
  check("assert (0); #10; $finish;", {"--max-time", "5"}, "fail", 2, "time_limit");
  check("assert (0); #10; $finish;", {"--max-time", "5", "--strict-time-limit"}, "fail", 5,
        "time_limit");
  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, PackedStringBytesPreserveStdoutAndStructuredVerdicts) {
  const auto dir =
      std::filesystem::temp_directory_path() / ("svpp_cli_bytes_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const auto source = dir / "tb.sv";
  const auto report = dir / "result.xml";
  // Invalid lead FF and broken sequence E2 Z surround valid UTF-8 and XML punctuation.
  // U+FFFF is valid in JSON but forbidden by XML 1.0.
  std::ofstream(source) << R"(module tb;
    initial begin
      $display("%s", 64'h41ff263cc3a9e25a);
      $display("%s", 64'hf09f908defbfbf21);
      $error("bad");
      $finish;
    end
  endmodule
  )";
  const auto plain = RunSvpp({source.string()});
  EXPECT_EQ(plain.exit_code, 2);
  EXPECT_EQ(plain.output, "A\xff&<\u00e9\xe2Z\n\U0001f40d\xef\xbf\xbf!\nbad\n");

  const auto run = RunSvpp({"--json", "--junit", report.string(), source.string()});
  EXPECT_EQ(run.exit_code, 2);
  yyjson_doc* doc = yyjson_read(run.output.data(), run.output.size(), 0);
  ASSERT_NE(doc, nullptr) << run.output;
  yyjson_val* root = yyjson_doc_get_root(doc);
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "schema")), "svpp.run/1");
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "verdict")), "fail");
  EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "error_count")), 1u);
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "stdout")),
               "A\ufffd&<\u00e9\ufffdZ\n\U0001f40d\xef\xbf\xbf!\nbad\n");
  yyjson_doc_free(doc);

  std::ifstream input(report);
  ASSERT_TRUE(input);
  const std::string xml{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  EXPECT_NE(xml.find("<failure "), std::string::npos);
  EXPECT_NE(
      xml.find("<system-out>A\ufffd&amp;&lt;\u00e9\ufffdZ\n\U0001f40d\ufffd!\nbad\n</system-out>"),
      std::string::npos);
  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, BatchNamesEscapeTruncatedUtf8AndXmlAttributes) {
  const auto dir =
      std::filesystem::temp_directory_path() / ("svpp_cli_names_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const auto source = dir / "tb.sv";
  const auto report = dir / "result.xml";
  std::ofstream(source) << "module tb; initial $finish; endmodule\n";
  const auto run = RunSvpp(
      {"batch", "--json", "--junit", report.string(), source.string(), "--run", "\u20ac\"&'\xe2"});
  EXPECT_EQ(run.exit_code, 0);
  yyjson_doc* doc = yyjson_read(run.output.data(), run.output.size(), 0);
  ASSERT_NE(doc, nullptr) << run.output;
  yyjson_val* root = yyjson_doc_get_root(doc);
  auto* item = yyjson_arr_get_first(yyjson_obj_get(root, "cases"));
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(item, "name")), "\u20ac\"&'\ufffd");
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(item, "verdict")), "pass");
  yyjson_doc_free(doc);

  std::ifstream input(report);
  ASSERT_TRUE(input);
  const std::string xml{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  EXPECT_NE(xml.find("name=\"\u20ac&quot;&amp;&apos;\ufffd\""), std::string::npos);
  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, FirstAssertionInStatsAndIncompleteBatch) {
  const auto dir =
      std::filesystem::temp_directory_path() / ("svpp_cli_stats_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const auto source = dir / "tb.sv";
  std::ofstream(source) << "module tb; initial begin\n"
                        << "#2; assert (0);\n"
                        << "#1; assert (0);\n"
                        << "$finish; end endmodule\n";
  const auto stats = RunSvpp({"--stats-json", source.string()});
  EXPECT_EQ(stats.exit_code, 2);
  yyjson_doc* doc = yyjson_read(stats.output.data(), stats.output.size(), 0);
  ASSERT_NE(doc, nullptr) << stats.output;
  yyjson_val* root = yyjson_doc_get_root(doc);
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "verdict")), "fail");
  EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "assertions_failed")), 2u);
  auto* first = yyjson_obj_get(root, "first_assertion_failure");
  EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(first, "time")), 2u);
  EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(first, "line")), 2u);
  yyjson_doc_free(doc);

  const auto batch =
      RunSvpp({"batch", "--json", "--max-time", "1", source.string(), "--run", "capped"});
  EXPECT_EQ(batch.exit_code, 0);
  doc = yyjson_read(batch.output.data(), batch.output.size(), 0);
  ASSERT_NE(doc, nullptr) << batch.output;
  root = yyjson_doc_get_root(doc);
  EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "passed")), 0u);
  EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "failed")), 0u);
  EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "incomplete")), 1u);
  auto* item = yyjson_arr_get_first(yyjson_obj_get(root, "cases"));
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(item, "verdict")), "incomplete");
  yyjson_doc_free(doc);
  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, FilelistStatsJsonDpiAndVpiFlags) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_cli_test_fl";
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
  const auto r1 = RunSvpp({"-F", (dir / "files.F").string(), "--stats-json"});
  EXPECT_EQ(r1.exit_code, 0) << r1.output;
  EXPECT_NE(r1.output.find("\"schema\":\"svpp.stats/1\""), std::string::npos) << r1.output;
  EXPECT_NE(r1.output.find("\"signals\":1"), std::string::npos) << r1.output;

  const auto r1_plain = RunSvpp({"-F", (dir / "files.F").string()});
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
  const auto r_dpi = RunSvpp({"-sv_lib", SVPP_DPI_SAMPLE_LIB_PATH, (dir / "dpi_cli.sv").string()});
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
  const auto r_vpi = RunSvpp({"--vpi", SVPP_VPI_SAMPLE_PLUGIN_PATH, (dir / "vpi_cli.sv").string()});
  EXPECT_EQ(r_vpi.exit_code, 0) << r_vpi.output;
  EXPECT_NE(r_vpi.output.find("VPI_END changes=2 final=7"), std::string::npos) << r_vpi.output;

  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, EvidenceSubcommandsDiagnoseAndCosim) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_cli_test_ev";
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

  const auto r_insp = RunSvpp({"inspect", sv_path.string(), "--query", "xpipe.*"});
  EXPECT_EQ(r_insp.exit_code, 0) << r_insp.output;
  EXPECT_NE(r_insp.output.find("\"kind\":\"inspect_state\""), std::string::npos);

  const auto r_cone = RunSvpp({"cone", sv_path.string(), "--signal", "xpipe.s2"});
  EXPECT_EQ(r_cone.exit_code, 0) << r_cone.output;
  EXPECT_NE(r_cone.output.find("\"kind\":\"active_driver_cone\""), std::string::npos);

  const auto r_xo = RunSvpp({"x-origin", sv_path.string(), "--signal", "xpipe.s2"});
  EXPECT_EQ(r_xo.exit_code, 0) << r_xo.output;
  EXPECT_NE(r_xo.output.find("\"x_origin_signal\":\"xpipe.s1\""), std::string::npos) << r_xo.output;

  const auto r_ww = RunSvpp({"wave-window", sv_path.string(), "--start", "0", "--end", "40"});
  EXPECT_EQ(r_ww.exit_code, 0) << r_ww.output;
  EXPECT_NE(r_ww.output.find("\"kind\":\"query_wave_window\""), std::string::npos);

  const auto r_diff = RunSvpp({"diff-traces", sv_clean.string(), sv_path.string()});
  EXPECT_EQ(r_diff.exit_code, 0) << r_diff.output;
  EXPECT_NE(r_diff.output.find("\"kind\":\"diff_traces\""), std::string::npos);
  EXPECT_NE(r_diff.output.find("\"first_divergence_time\":"), std::string::npos) << r_diff.output;

  const auto r_diag =
      RunSvpp({"diagnose", sv_path.string(), "--signal", "xpipe.s2", "--ollama-port", "1"});
  EXPECT_EQ(r_diag.exit_code, 0) << r_diag.output;
  EXPECT_NE(r_diag.output.find("\"schema\":\"svpp.diagnose/1\""), std::string::npos);

  const auto r_cosim = RunSvpp({"cosim", sv_clean.string(), "--ref", sv_clean.string()});
  EXPECT_EQ(r_cosim.exit_code, 0) << r_cosim.output;
  EXPECT_NE(r_cosim.output.find("\"schema\":\"svpp.cosim/1\""), std::string::npos);
  EXPECT_NE(r_cosim.output.find("\"equivalent\":true"), std::string::npos) << r_cosim.output;

  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, RealCocotbPythonEndToEnd) {
  if (!svpp::vpi::DiscoverCocotbEnv().has_value()) {
    GTEST_SKIP() << "cocotb 2.1.0 not installed on host";
  }
  const auto cocotb_dir = std::filesystem::path(SVPP_SOURCE_DIR) / "tests/fixtures/cocotb";
  const auto results_xml = std::filesystem::temp_directory_path() / "svpp_cli_cocotb_results.xml";
  (void)::setenv("COCOTB_RESULTS_FILE", results_xml.c_str(), 1);
  const auto r =
      RunSvpp({"cocotb", (cocotb_dir / "cocotb_counter.sv").string(), "--module",
               "test_cocotb_counter", "--pythonpath", cocotb_dir.string(), "--max-time", "500"});
  std::filesystem::remove(results_xml);
  EXPECT_EQ(r.exit_code, 0) << r.output;
  EXPECT_NE(r.output.find("SVL cocotb Clock+RisingEdge PASSED"), std::string::npos) << r.output;
  EXPECT_NE(r.output.find("PASS=1 FAIL=0"), std::string::npos) << r.output;
}

TEST(SvppCliTest, RealCocotbSvFeaturesPlusargsFstAndFailExitCode) {
  if (!svpp::vpi::DiscoverCocotbEnv().has_value()) {
    GTEST_SKIP() << "cocotb not installed on host";
  }
  const auto cocotb_dir = std::filesystem::path(SVPP_SOURCE_DIR) / "tests/fixtures/cocotb";
  const auto results_ok =
      std::filesystem::temp_directory_path() / "svpp_cli_cocotb_sv_features.xml";
  const auto fst_file = std::filesystem::temp_directory_path() / "svpp_cli_cocotb_sv_features.fst";
  std::filesystem::remove(results_ok);
  std::filesystem::remove(fst_file);
  (void)::setenv("COCOTB_RESULTS_FILE", results_ok.c_str(), 1);

  const auto r_ok =
      RunSvpp({"cocotb", (cocotb_dir / "cocotb_sv_features.sv").string(), "--module",
               "test_cocotb_sv_features", "--pythonpath", cocotb_dir.string(), "--fst",
               fst_file.string(), "--max-time", "500000", "+UVM_TESTNAME=sv_feat_test"});
  EXPECT_EQ(r_ok.exit_code, 0) << r_ok.output;
  EXPECT_NE(r_ok.output.find("SVPP cocotb SV features PASSED"), std::string::npos) << r_ok.output;
  EXPECT_TRUE(std::filesystem::exists(fst_file));
  std::filesystem::remove(results_ok);
  std::filesystem::remove(fst_file);

  const auto results_fail = std::filesystem::temp_directory_path() / "svpp_cli_cocotb_fail.xml";
  std::filesystem::remove(results_fail);
  (void)::setenv("COCOTB_RESULTS_FILE", results_fail.c_str(), 1);
  const auto r_fail =
      RunSvpp({"cocotb", (cocotb_dir / "cocotb_sv_features.sv").string(), "--module",
               "test_cocotb_fail", "--pythonpath", cocotb_dir.string(), "--max-time", "500000"});
  std::filesystem::remove(results_fail);
  EXPECT_NE(r_fail.exit_code, 0) << r_fail.output;
  EXPECT_NE(r_fail.output.find("FAIL=1"), std::string::npos) << r_fail.output;
}

TEST(SvppCliTest, RealPyuvmEndToEndWithRalFactoryAndScoreboard) {
  auto env = svpp::vpi::DiscoverCocotbEnv();
  if (!env.has_value()) {
    GTEST_SKIP() << "cocotb not installed on host";
  }
  const std::string py_check =
      "\"" + env->python_bin.string() + "\" -c \"import pyuvm\" 2>/dev/null";
  if (std::system(py_check.c_str()) != 0) {
    GTEST_SKIP() << "pyuvm not installed in host Python environment";
  }
  const auto cocotb_dir = std::filesystem::path(SVPP_SOURCE_DIR) / "tests/fixtures/cocotb";
  const auto results_xml = std::filesystem::temp_directory_path() / "svpp_cli_pyuvm_e2e.xml";
  const auto fst_file = std::filesystem::temp_directory_path() / "svpp_cli_pyuvm_e2e.fst";
  std::filesystem::remove(results_xml);
  std::filesystem::remove(fst_file);
  (void)::setenv("COCOTB_RESULTS_FILE", results_xml.c_str(), 1);

  const auto r = RunSvpp({"cocotb", (cocotb_dir / "pyuvm_alu_reg.sv").string(), "--module",
                          "test_pyuvm_e2e", "--pythonpath", cocotb_dir.string(), "--fst",
                          fst_file.string(), "--max-time", "500000", "+PYUVM_OPS=20"});
  EXPECT_EQ(r.exit_code, 0) << r.output;
  EXPECT_NE(r.output.find("PYUVM_E2E_BASE_PASSED ops=20"), std::string::npos) << r.output;
  EXPECT_NE(r.output.find("PYUVM_E2E_FACTORY_PASSED ops=8"), std::string::npos) << r.output;
  EXPECT_NE(r.output.find("TESTS=2 PASS=2 FAIL=0"), std::string::npos) << r.output;
  EXPECT_TRUE(std::filesystem::exists(fst_file));
  std::filesystem::remove(results_xml);
  std::filesystem::remove(fst_file);
}

TEST(SvppCliTest, SimOnlyModeRejectsCrvAndCoverageWithExitCode4) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_cli_v07_simonly";
  std::filesystem::create_directories(dir);
  const auto crv_sv = dir / "crv.sv";
  {
    std::ofstream out(crv_sv);
    out << "class P; rand int x; constraint c { x > 0; } endclass\n"
           "module top; P p; initial begin p = new(); void'(p.randomize()); end endmodule\n";
  }
  const auto cov_sv = dir / "cov.sv";
  {
    std::ofstream out(cov_sv);
    out << "module top; covergroup cg; cp: coverpoint 1; endgroup endmodule\n";
  }

  const auto r1 = RunSvpp({"--sim-only", crv_sv.string()});
  EXPECT_EQ(r1.exit_code, 4) << r1.output;

  const auto r2 = RunSvpp({"--sim-only", cov_sv.string()});
  EXPECT_EQ(r2.exit_code, 4) << r2.output;

  std::filesystem::remove_all(dir);
}

#if defined(SVPP_HAS_CRAVE) && defined(SVPP_HAS_FC4SC)
TEST(SvppCliTest, CrvCoverageSeedSolverCovOutMergeAndReport) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_cli_v07_crv_cov";
  std::filesystem::create_directories(dir);
  const auto sv_path = dir / "crv_cov.sv";
  {
    std::ofstream out(sv_path);
    out << R"sv(
class Txn;
  rand bit [1:0] mode;
  constraint c_valid { mode inside {[0:3]}; }
endclass
module top;
  covergroup cg with function sample(bit [1:0] m);
    cp_m: coverpoint m {
      bins m0 = {0};
      bins m1 = {1};
      bins m2 = {2};
      bins m3 = {3};
    }
  endgroup
  Txn t;
  cg c;
  initial begin
    t = new();
    c = new();
    for (int i = 0; i < 8; i = i + 1) begin
      void'(t.randomize());
      c.sample(t.mode);
    end
    $display("DONE cov=%0d", c.get_inst_coverage());
  end
endmodule
)sv";
  }

  const auto xml_a = dir / "seed_a.xml";
  const auto xml_b = dir / "seed_b.xml";
  const auto xml_m = dir / "merged.xml";

  const auto run_a =
      RunSvpp({"--seed", "11", "--solver", "z3", "--cov-out", xml_a.string(), sv_path.string()});
  EXPECT_EQ(run_a.exit_code, 0) << run_a.output;
  EXPECT_NE(run_a.output.find("DONE cov="), std::string::npos) << run_a.output;
  EXPECT_TRUE(std::filesystem::exists(xml_a));

  auto run_b =
      RunSvpp({"--seed", "29", "--solver", "cudd", "--cov-out", xml_b.string(), sv_path.string()});
  if (run_b.exit_code != 0 &&
      run_b.output.find("CRAVE backend 'crave:CUDD' is not available in this build") !=
          std::string::npos) {
    run_b =
        RunSvpp({"--seed", "29", "--solver", "z3", "--cov-out", xml_b.string(), sv_path.string()});
  }
  EXPECT_EQ(run_b.exit_code, 0) << run_b.output;
  EXPECT_TRUE(std::filesystem::exists(xml_b));

  const auto merge_res =
      RunSvpp({"cov-merge", xml_a.string(), xml_b.string(), "-o", xml_m.string()});
  EXPECT_EQ(merge_res.exit_code, 0) << merge_res.output;
  EXPECT_TRUE(std::filesystem::exists(xml_m));

  const auto rep_res = RunSvpp({"cov-report", "--json", xml_m.string()});
  EXPECT_EQ(rep_res.exit_code, 0) << rep_res.output;
  EXPECT_NE(rep_res.output.find("\"total_coverage_pct\""), std::string::npos) << rep_res.output;
  EXPECT_NE(rep_res.output.find("\"cp_m\""), std::string::npos) << rep_res.output;

  std::filesystem::remove_all(dir);
}
#endif

TEST(SvppCliTest, PreprocessOnlyChecksMacrosWithoutResolvingNames) {
  const auto dir =
      std::filesystem::temp_directory_path() / ("svpp_cli_pp_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const auto file = dir / "input.sv";
  std::ofstream(dir / "defs.svh") << "`define CAT(a,b) a``b\n";
  std::ofstream(file) << "`include \"defs.svh\"\n"
                         "`ifndef ENABLE\n`missing_macro\n`endif\n"
                         "module top; initial $display(`CAT(missing,_signal)); endmodule\n";
  const auto pp = RunSvpp({"check", "--preprocess-only", "-I", dir.string(), "-D", "ENABLE",
                           "--diag-format=json", file.string()});
  EXPECT_EQ(pp.exit_code, 0) << pp.output;
  const auto compile = RunSvpp({"check", "-D", "ENABLE", file.string()});
  EXPECT_EQ(compile.exit_code, 1) << compile.output;
  EXPECT_NE(compile.output.find("missing_signal"), std::string::npos) << compile.output;
  const auto invalid = RunSvpp({"check", "--preprocess-only", file.string()});
  EXPECT_EQ(invalid.exit_code, 1) << invalid.output;
  EXPECT_NE(invalid.output.find("missing_macro"), std::string::npos) << invalid.output;
  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, NegativeMatrixExitCodesDiagFormatsAndWarningFlags) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_cli_v09_diag_matrix";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  // 1. Exit 0: clean SV via `sv++` and `sv++ check` with JSON & SARIF formats.
  const auto clean_sv = dir / "clean.sv";
  {
    std::ofstream out(clean_sv);
    out << "module top; initial begin $display(\"CLEAN_OK\"); $finish; end endmodule\n";
  }
  const auto r_ok = RunSvpp({clean_sv.string()});
  EXPECT_EQ(r_ok.exit_code, 0) << r_ok.output;
  EXPECT_NE(r_ok.output.find("CLEAN_OK"), std::string::npos);

  const auto r_chk_json = RunSvpp({"check", "--diag-format=json", clean_sv.string()});
  EXPECT_EQ(r_chk_json.exit_code, 0) << r_chk_json.output;
  {
    yyjson_doc* doc = yyjson_read(r_chk_json.output.data(), r_chk_json.output.size(), 0);
    ASSERT_NE(doc, nullptr) << r_chk_json.output;
    yyjson_val* root = yyjson_doc_get_root(doc);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "schema")), "svpp.diagnostics/1");
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "error_count")), 0u);
    yyjson_doc_free(doc);
  }

  // 2. Exit 1: malformed SV with multiple syntax errors -> human snippets+carets, JSON, SARIF.
  const auto bad_sv = dir / "multi_syntax_err.sv";
  {
    std::ofstream out(bad_sv);
    out << "module bad1;\n"
           "  logic [7:0] x;\n"
           "  assign x = ;\n"
           "  initial begin\n"
           "    x = ;\n"
           "  end\n"
           "endmodule\n"
           "module bad2;\n"
           "  logic [7:0] y = ;\n"
           "endmodule\n";
  }
  const auto r_bad_human = RunSvpp({"check", "--diag-format=human", bad_sv.string()});
  EXPECT_EQ(r_bad_human.exit_code, 1) << r_bad_human.output;
  EXPECT_NE(r_bad_human.output.find("error["), std::string::npos) << r_bad_human.output;
  EXPECT_NE(r_bad_human.output.find("^"), std::string::npos) << r_bad_human.output;
  EXPECT_NE(r_bad_human.output.find("errors generated."), std::string::npos) << r_bad_human.output;

  const auto r_bad_json = RunSvpp({"--diag-format=json", bad_sv.string()});
  EXPECT_EQ(r_bad_json.exit_code, 1) << r_bad_json.output;
  {
    yyjson_doc* doc = yyjson_read(r_bad_json.output.data(), r_bad_json.output.size(), 0);
    ASSERT_NE(doc, nullptr) << r_bad_json.output;
    yyjson_val* root = yyjson_doc_get_root(doc);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "schema")), "svpp.diagnostics/1");
    EXPECT_GE(yyjson_get_uint(yyjson_obj_get(root, "error_count")), 3u) << r_bad_json.output;
    yyjson_doc_free(doc);
  }

  const auto r_bad_sarif = RunSvpp({"check", "--diag-format=sarif", bad_sv.string()});
  EXPECT_EQ(r_bad_sarif.exit_code, 1) << r_bad_sarif.output;
  {
    yyjson_doc* doc = yyjson_read(r_bad_sarif.output.data(), r_bad_sarif.output.size(), 0);
    ASSERT_NE(doc, nullptr) << r_bad_sarif.output;
    yyjson_val* root = yyjson_doc_get_root(doc);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "version")), "2.1.0");
    yyjson_val* runs = yyjson_obj_get(root, "runs");
    ASSERT_EQ(yyjson_arr_size(runs), 1u);
    yyjson_val* results = yyjson_obj_get(yyjson_arr_get_first(runs), "results");
    EXPECT_GE(yyjson_arr_size(results), 3u) << r_bad_sarif.output;
    yyjson_doc_free(doc);
  }

  // 3. `-Werror` & `-Wno-<id>` warning control on macro redefinition.
  const auto warn_sv = dir / "warn_macro.sv";
  {
    std::ofstream out(warn_sv);
    out << "`define FOO 1\n"
           "`define FOO 2\n"
           "module top;\n"
           "  initial begin $display(\"FOO=%0d\", `FOO); $finish; end\n"
           "endmodule\n";
  }
  const auto r_warn_default = RunSvpp({warn_sv.string()});
  EXPECT_EQ(r_warn_default.exit_code, 0) << r_warn_default.output;
  EXPECT_NE(r_warn_default.output.find("warning[W1501]"), std::string::npos)
      << r_warn_default.output;

  const auto r_werror = RunSvpp({"-Werror", warn_sv.string()});
  EXPECT_EQ(r_werror.exit_code, 1) << r_werror.output;
  EXPECT_NE(r_werror.output.find("[-Werror=macro-redefined]"), std::string::npos)
      << r_werror.output;

  const auto r_wno_slug = RunSvpp({"-Werror", "-Wno-macro-redefined", warn_sv.string()});
  EXPECT_EQ(r_wno_slug.exit_code, 0) << r_wno_slug.output;
  EXPECT_EQ(r_wno_slug.output.find("W1501"), std::string::npos) << r_wno_slug.output;

  const auto r_wno_code = RunSvpp({"-Werror", "-Wno-W1501", warn_sv.string()});
  EXPECT_EQ(r_wno_code.exit_code, 0) << r_wno_code.output;

  // 4. Exit 2: runtime fault (task-form `$cast` mismatch) and SVA assertion failure.
  const auto runtime_err_sv = dir / "runtime_err.sv";
  {
    std::ofstream out(runtime_err_sv);
    out << "module top;\n"
           "  typedef enum int { A = 0, B = 1 } mode_e;\n"
           "  mode_e m;\n"
           "  initial begin $cast(m, 99); $finish; end\n"
           "endmodule\n";
  }
  const auto r_runtime = RunSvpp({runtime_err_sv.string()});
  EXPECT_EQ(r_runtime.exit_code, 2) << r_runtime.output;

  const auto sva_fail_sv = dir / "sva_fail.sv";
  {
    std::ofstream out(sva_fail_sv);
    out << "module top;\n"
           "  logic clk = 0, a = 0;\n"
           "  always #5 clk = ~clk;\n"
           "  assert property (@(posedge clk) a == 1'b1);\n"
           "  initial begin #12; $finish; end\n"
           "endmodule\n";
  }
  const auto r_sva = RunSvpp({sva_fail_sv.string()});
  EXPECT_EQ(r_sva.exit_code, 2) << r_sva.output;

  // 5. Exit 3: bad CLI flags, bad --diag-format, missing file, broken filelists, missing DPI/VPI.
  EXPECT_EQ(RunSvpp({"--totally-bogus-flag", clean_sv.string()}).exit_code, 3);
  EXPECT_EQ(RunSvpp({"--diag-format=xml", clean_sv.string()}).exit_code, 3);
  EXPECT_EQ(RunSvpp({"--top"}).exit_code, 3);
  EXPECT_EQ(RunSvpp({(dir / "does_not_exist.sv").string()}).exit_code, 3);
  EXPECT_EQ(RunSvpp({"-f", (dir / "missing_filelist.f").string()}).exit_code, 3);

  const auto bad_fl = dir / "broken.f";
  {
    std::ofstream out(bad_fl);
    out << "--unknown-filelist-opt\n" << clean_sv.string() << "\n";
  }
  EXPECT_EQ(RunSvpp({"-f", bad_fl.string()}).exit_code, 3);

  const auto r_missing_dpi =
      RunSvpp({"-sv_lib", (dir / "libmissing_dpi.so").string(), clean_sv.string()});
  EXPECT_EQ(r_missing_dpi.exit_code, 3) << r_missing_dpi.output;

  const auto r_missing_vpi =
      RunSvpp({"--vpi", (dir / "missing_vpi.so").string(), clean_sv.string()});
  EXPECT_EQ(r_missing_vpi.exit_code, 3) << r_missing_vpi.output;

  // 6. Exit 4: `--sim-only` with `--diag-format=json` emits E2004 cleanly.
  const auto simonly_sv = dir / "simonly_crv.sv";
  {
    std::ofstream out(simonly_sv);
    out << "class P; rand int x; endclass module top; endmodule\n";
  }
  const auto r_simonly =
      RunSvpp({"check", "--sim-only", "--diag-format=json", simonly_sv.string()});
  EXPECT_EQ(r_simonly.exit_code, 4) << r_simonly.output;
  EXPECT_NE(r_simonly.output.find("\"code\":\"E2004\""), std::string::npos) << r_simonly.output;

  // 7. Exit 5: `--strict-time-limit` reached.
  const auto inf_clk_sv = dir / "inf_clk.sv";
  {
    std::ofstream out(inf_clk_sv);
    out << "module top; logic clk = 0; always #5 clk = ~clk; endmodule\n";
  }
  const auto r_tlim = RunSvpp({"--max-time", "20", "--strict-time-limit", inf_clk_sv.string()});
  EXPECT_EQ(r_tlim.exit_code, 5) << r_tlim.output;

  std::filesystem::remove_all(dir);
}

CmdOutput RunSvppWithStdin(const std::vector<std::string>& args, std::string_view stdin_data) {
  std::array<int, 2> out_fds{-1, -1};
  std::array<int, 2> in_fds{-1, -1};
  if (::pipe(out_fds.data()) != 0) {
    return {};
  }
  if (::pipe(in_fds.data()) != 0) {
    ::close(out_fds[0]);
    ::close(out_fds[1]);
    return {};
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(out_fds[0]);
    ::close(out_fds[1]);
    ::close(in_fds[0]);
    ::close(in_fds[1]);
    return {};
  }
  if (pid == 0) {
    ::close(out_fds[0]);
    ::close(in_fds[1]);
    (void)::dup2(in_fds[0], STDIN_FILENO);
    (void)::dup2(out_fds[1], STDOUT_FILENO);
    (void)::dup2(out_fds[1], STDERR_FILENO);
    ::close(in_fds[0]);
    ::close(out_fds[1]);

    std::vector<std::string> storage;
    storage.reserve(args.size() + 1);
    storage.emplace_back(SVPP_CLI_BIN_PATH);
    for (const auto& a : args) {
      storage.push_back(a);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& s : storage) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);
    ::execv(SVPP_CLI_BIN_PATH, argv.data());
    ::_exit(127);
  }
  ::close(out_fds[1]);
  ::close(in_fds[0]);
  if (!stdin_data.empty()) {
    const ssize_t written = ::write(in_fds[1], stdin_data.data(), stdin_data.size());
    (void)written;
  }
  ::close(in_fds[1]);

  CmdOutput res;
  std::array<char, 1024> buf{};
  while (true) {
    const ssize_t n = ::read(out_fds[0], buf.data(), buf.size());
    if (n <= 0) {
      break;
    }
    res.output.append(buf.data(), static_cast<size_t>(n));
  }
  ::close(out_fds[0]);
  int status = 0;
  (void)::waitpid(pid, &status, 0);
  res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return res;
}

TEST(SvppCliTest, FstCheckpointTimescalePlusargsAndInteractiveConsole) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_cli_test_v10";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  const auto sv_path = dir / "counter.sv";
  {
    std::ofstream out(sv_path);
    out << "module top;\n"
        << "  logic clk = 0;\n"
        << "  logic [7:0] cnt = 0;\n"
        << "  logic [7:0] extra = 8'h01;\n"
        << "  wire [7:0] sum;\n"
        << "  assign sum = cnt + extra;\n"
        << "  always #5 clk = ~clk;\n"
        << "  always @(posedge clk) begin\n"
        << "    cnt <= cnt + 8'd1;\n"
        << "    $display(\"TICK t=%0t cnt=%0d sum=%0d\", $time, cnt, sum);\n"
        << "  end\n"
        << "  initial begin\n"
        << "    #60;\n"
        << "    $display(\"FINAL cnt=%0d\", cnt);\n"
        << "    $finish;\n"
        << "  end\n"
        << "endmodule\n";
  }

  // 1. `--fst`, `--vcd`, `-timescale 1ns/1ps`, and multiple `+plusargs` forwarding.
  const auto fst_path = dir / "out.fst";
  const auto vcd_path = dir / "out.vcd";
  const auto r_run = RunSvpp({
      "-timescale",
      "1ns/1ps",
      "+DEBUG",
      "+COUNT=42",
      "+UVM_TESTNAME=smoke",
      "--vcd",
      vcd_path.string(),
      "--fst",
      fst_path.string(),
      sv_path.string(),
  });
  EXPECT_EQ(r_run.exit_code, 0) << r_run.output;
  EXPECT_TRUE(std::filesystem::exists(fst_path));
  EXPECT_TRUE(std::filesystem::exists(vcd_path));

  // Verify `-timescale 1ns/1ps` took effect in VCD header.
  {
    std::ifstream vf(vcd_path);
    std::string vcd_txt((std::istreambuf_iterator<char>(vf)), std::istreambuf_iterator<char>());
    EXPECT_NE(vcd_txt.find("$timescale 1ps $end"), std::string::npos);
  }

  // Verify `sv++ inspect` and `sv++ diff-traces` auto-load `.fst` with zero divergence vs `.vcd`.
  const auto r_insp = RunSvpp({"inspect", fst_path.string(), "--time", "55000"});
  EXPECT_EQ(r_insp.exit_code, 0) << r_insp.output;
  EXPECT_NE(r_insp.output.find("top.cnt"), std::string::npos) << r_insp.output;

  const auto r_diff =
      RunSvpp({"diff-traces", "--fail-on-diff", vcd_path.string(), fst_path.string()});
  EXPECT_EQ(r_diff.exit_code, 0) << r_diff.output;

  // Invalid `-timescale` fails with exit code 3.
  const auto r_bad_ts = RunSvpp({"-timescale", "1ps/1ns", sv_path.string()});
  EXPECT_EQ(r_bad_ts.exit_code, 3) << r_bad_ts.output;

  // 2. CLI `--save` at `--max-time 25` + `--restart` produces bit-for-bit identical stdout.
  const auto ckpt_path = dir / "mid.ckpt";
  const auto r_p1 = RunSvpp({"--max-time", "25", "--save", ckpt_path.string(), sv_path.string()});
  EXPECT_EQ(r_p1.exit_code, 0) << r_p1.output;
  ASSERT_TRUE(std::filesystem::exists(ckpt_path));

  const auto r_p2 = RunSvpp({"--restart", ckpt_path.string(), sv_path.string()});
  EXPECT_EQ(r_p2.exit_code, 0) << r_p2.output;
  EXPECT_EQ(r_p1.output + r_p2.output, r_run.output);

  // 3. Interactive CLI console (`sv++ -i`) driven via deterministic piped stdin.
  const auto i_ckpt = dir / "interactive.ckpt";
  const auto i_fst = dir / "interactive.fst";
  const std::string script =
      "help\n"
      "scopes\n"
      "signals top.c*\n"
      "break @15\n"
      "watch top.cnt == 8'd3\n"
      "breakpoints\n"
      "run\n"
      "examine top.cnt\n"
      "force top.extra 8'h10\n"
      "step delta\n"
      "examine top.sum\n"
      "save " +
      i_ckpt.string() +
      "\n"
      "release top.extra\n"
      "deposit top.extra 8'h05\n"
      "step 1\n"
      "delete 1\n"
      "run\n"
      "wave " +
      i_fst.string() +
      "\n"
      "restart " +
      i_ckpt.string() +
      "\n"
      "examine top.extra\n"
      "quit\n";
  const auto r_inter = RunSvppWithStdin({"-i", sv_path.string()}, script);
  EXPECT_EQ(r_inter.exit_code, 0) << r_inter.output;
  EXPECT_NE(r_inter.output.find("breakpoint #1 set at @15"), std::string::npos) << r_inter.output;
  EXPECT_NE(r_inter.output.find("watchpoint #2 set on top.cnt"), std::string::npos)
      << r_inter.output;
  EXPECT_NE(r_inter.output.find("stop=breakpoint_time"), std::string::npos) << r_inter.output;
  EXPECT_NE(r_inter.output.find("stop=watchpoint"), std::string::npos) << r_inter.output;
  EXPECT_NE(r_inter.output.find("saved checkpoint"), std::string::npos) << r_inter.output;
  EXPECT_NE(r_inter.output.find("restarted checkpoint"), std::string::npos) << r_inter.output;
  EXPECT_NE(r_inter.output.find("[FORCED"), std::string::npos) << r_inter.output;
  EXPECT_TRUE(std::filesystem::exists(i_fst));

  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, BareInvocationIsConciseAndHelpIsClean) {
  // 1. Bare `sv++` with no arguments prints a short brief banner pointing to `--help`
  //    instead of dumping the entire multi-screen option table.
  const auto bare = RunSvpp({});
  EXPECT_EQ(bare.exit_code, 3) << bare.output;
  EXPECT_NE(bare.output.find("sv++ "), std::string::npos) << bare.output;
  EXPECT_NE(bare.output.find("sv++ --help"), std::string::npos) << bare.output;
  EXPECT_EQ(bare.output.find("--lp-corrupt"), std::string::npos) << bare.output;
  EXPECT_EQ(bare.output.find("--strict-time-limit"), std::string::npos) << bare.output;
  const auto bare_lines = std::count(bare.output.begin(), bare.output.end(), '\n');
  EXPECT_LE(bare_lines, 12) << "Bare `sv++` banner too verbose (" << bare_lines << " lines):\n"
                            << bare.output;

  // 2. `sv++ --help` prints full usage with zero third-party tool names or banned copy.
  const auto help = RunSvpp({"--help"});
  EXPECT_EQ(help.exit_code, 0) << help.output;
  EXPECT_NE(help.output.find("Simulation Options:"), std::string::npos) << help.output;
  EXPECT_EQ(help.output.find("pure"), std::string::npos) << help.output;
  EXPECT_EQ(help.output.find("Studio"), std::string::npos) << help.output;
  EXPECT_EQ(help.output.find("GTKWave"), std::string::npos) << help.output;
  EXPECT_NE(help.output.find("--max-macro-expansions"), std::string::npos) << help.output;
  EXPECT_NE(help.output.find("--max-expanded-mb"), std::string::npos) << help.output;
  EXPECT_NE(help.output.find("-vcs-compat"), std::string::npos) << help.output;
}

TEST(SvppCliTest, Wave41BudgetsVcsCompatAndFilelistDirFlag) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_cli_wave41";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir / "sub" / "inc");

  // 1. `-max-macro-expansions` & `--max-expanded-mb`: tight budget rejects, raised budget passes.
  const auto macro_sv = dir / "macro_budget.sv";
  {
    std::ofstream out(macro_sv);
    out << "`define STEP(x) ((x) + 1)\n"
           "module top;\n"
           "  int v;\n"
           "  initial begin\n"
           "    v = `STEP(`STEP(`STEP(`STEP(`STEP(`STEP(0))))));\n"
           "    $display(\"MB_OK=%0d\", v);\n"
           "    $finish;\n"
           "  end\n"
           "endmodule\n";
  }
  const auto r_tight = RunSvpp({"-max-macro-expansions", "3", macro_sv.string()});
  EXPECT_EQ(r_tight.exit_code, 1) << r_tight.output;

  const auto r_ok_budget =
      RunSvpp({"--max-macro-expansions", "64", "--max-expanded-mb", "16", macro_sv.string()});
  EXPECT_EQ(r_ok_budget.exit_code, 0) << r_ok_budget.output;
  EXPECT_NE(r_ok_budget.output.find("MB_OK=6"), std::string::npos) << r_ok_budget.output;

  // 2. `-vcs-compat` enables legacy `=?=` and `!?=` operators.
  const auto vcs_sv = dir / "vcs_ops.sv";
  {
    std::ofstream out(vcs_sv);
    out << "module top;\n"
           "  logic [3:0] a = 4'b10x1;\n"
           "  logic [3:0] b = 4'b10z1;\n"
           "  initial begin\n"
           "    if ((a =?= b) && !(a !?= b)) $display(\"VCS_COMPAT_OK\");\n"
           "    $finish;\n"
           "  end\n"
           "endmodule\n";
  }
  const auto r_no_vcs = RunSvpp({vcs_sv.string()});
  EXPECT_NE(r_no_vcs.exit_code, 0) << r_no_vcs.output;

  const auto r_vcs = RunSvpp({"-vcs-compat", vcs_sv.string()});
  EXPECT_EQ(r_vcs.exit_code, 0) << r_vcs.output;
  EXPECT_NE(r_vcs.output.find("VCS_COMPAT_OK"), std::string::npos) << r_vcs.output;

  // 3. `-C <dir>`, `$VAR` env expansion, `-top`, and `-v` inside `-f` filelist.
  {
    std::ofstream hdr(dir / "sub" / "inc" / "fl_defs.svh");
    hdr << "`define FL_MAGIC 8'h55\n";
  }
  {
    std::ofstream lib(dir / "sub" / "helper_lib.sv");
    lib << "module helper_m(output logic [7:0] q);\n"
           "  assign q = 8'h11;\n"
           "endmodule\n";
  }
  {
    std::ofstream top(dir / "sub" / "fl_top.sv");
    top << "`include \"fl_defs.svh\"\n"
           "module fl_top;\n"
           "  logic [7:0] q;\n"
           "  helper_m u_h(.q(q));\n"
           "  initial begin\n"
           "`ifdef DEAD_BRANCH\n"
           "    $display(\"DEAD\");\n"
           "`endif\n"
           "    #1;\n"
           "    $display(\"FL_C_OK=%0h\", q + `FL_MAGIC);\n"
           "    $finish;\n"
           "  end\n"
           "endmodule\n";
  }
  const auto fl_path = dir / "design.f";
  {
    std::ofstream fl(fl_path);
    fl << "-C $SVPP_WAVE41_SUB\n"
       << "+incdir+inc\n"
       << "-v helper_lib.sv\n"
       << "-top fl_top\n"
       << "fl_top.sv\n";
  }
  (void)::setenv("SVPP_WAVE41_SUB", (dir / "sub").string().c_str(), 1);
  const auto r_fl = RunSvpp({"-f", fl_path.string()});
  (void)::unsetenv("SVPP_WAVE41_SUB");
  EXPECT_EQ(r_fl.exit_code, 0) << r_fl.output;
  EXPECT_NE(r_fl.output.find("FL_C_OK=66"), std::string::npos) << r_fl.output;

  // 4. `kdb-dump --json` captures inactive preprocessor ranges count.
  const auto kdb_sv = dir / "kdb_inactive.sv";
  {
    std::ofstream out(kdb_sv);
    out << "module kdb_m(input logic clk, input logic d, output logic q);\n"
           "`ifdef NEVER_DEFINED\n"
           "  logic unused;\n"
           "`endif\n"
           "  always_ff @(posedge clk) q <= d;\n"
           "endmodule\n";
  }
  const auto r_kdb = RunSvpp({"kdb-dump", "--json", kdb_sv.string()});
  EXPECT_EQ(r_kdb.exit_code, 0) << r_kdb.output;
  EXPECT_NE(r_kdb.output.find("\"inactive_ranges\":1"), std::string::npos) << r_kdb.output;

  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, ExplicitElseAssertionActionVerdictsAndExitCodes) {
  const auto dir = std::filesystem::temp_directory_path() /
                   ("svpp_cli_else_assert_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const auto source = dir / "tb.sv";
  const auto report = dir / "result.xml";
  auto read_xml = [&]() {
    std::ifstream input(report);
    EXPECT_TRUE(input);
    return std::string{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  };

  // 1. Handled immediate, deferred #0, and concurrent assertions pass with exit code 0 and
  //    emit no `<failure>` element in `--junit` XML.
  {
    std::ofstream(source) << R"sv(module tb;
  logic clk = 1'b0;
  int flag = 0;
  p_c: assert property (@(posedge clk) 0) else flag = flag + 1;
  initial begin
    assert (0) else flag = flag + 1;
    assert #0 (0) else flag = flag + 1;
    #5 clk = 1'b1;
    #5 $finish;
  end
endmodule
)sv";
    const auto plain = RunSvpp({source.string()});
    EXPECT_EQ(plain.exit_code, 0) << plain.output;
    EXPECT_EQ(plain.output.find("sv++: fail:"), std::string::npos) << plain.output;

    std::filesystem::remove(report);
    const auto run = RunSvpp({"--json", "--junit", report.string(), source.string()});
    EXPECT_EQ(run.exit_code, 0) << run.output;
    yyjson_doc* doc = yyjson_read(run.output.data(), run.output.size(), 0);
    ASSERT_NE(doc, nullptr) << run.output;
    yyjson_val* root = yyjson_doc_get_root(doc);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "verdict")), "pass");
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "assertions_failed")), 3u);
    EXPECT_EQ(yyjson_obj_get(root, "first_assertion_failure"), nullptr);
    yyjson_doc_free(doc);
    const std::string xml = read_xml();
    EXPECT_EQ(xml.find("<failure "), std::string::npos) << xml;
    EXPECT_NE(xml.find("failures=\"0\""), std::string::npos) << xml;
  }

  // 2. Handled assertion calling $error still fails via error_count > 0 (exit code 2 + JUnit).
  {
    std::ofstream(source) << R"sv(module tb;
  initial begin
    assert (0) else $error("boom");
    $finish;
  end
endmodule
)sv";
    std::filesystem::remove(report);
    const auto run = RunSvpp({"--json", "--junit", report.string(), source.string()});
    EXPECT_EQ(run.exit_code, 2) << run.output;
    yyjson_doc* doc = yyjson_read(run.output.data(), run.output.size(), 0);
    ASSERT_NE(doc, nullptr) << run.output;
    yyjson_val* root = yyjson_doc_get_root(doc);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "verdict")), "fail");
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "assertions_failed")), 1u);
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "error_count")), 1u);
    yyjson_doc_free(doc);
    const std::string xml = read_xml();
    EXPECT_NE(xml.find("<failure "), std::string::npos) << xml;
    EXPECT_NE(xml.find("failures=\"1\""), std::string::npos) << xml;
  }

  // 3. Handled assertion followed by unhandled assertion reports the unhandled line + JUnit.
  {
    std::ofstream(source) << R"sv(module tb;
  int flag = 0;
  initial begin
    assert (0) else flag = 1;
    #5 assert (0);
    $finish;
  end
endmodule
)sv";
    std::filesystem::remove(report);
    const auto run = RunSvpp({"--json", "--junit", report.string(), source.string()});
    EXPECT_EQ(run.exit_code, 2) << run.output;
    yyjson_doc* doc = yyjson_read(run.output.data(), run.output.size(), 0);
    ASSERT_NE(doc, nullptr) << run.output;
    yyjson_val* root = yyjson_doc_get_root(doc);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "verdict")), "fail");
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "assertions_failed")), 2u);
    auto* first = yyjson_obj_get(root, "first_assertion_failure");
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(first, "time")), 5u);
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(first, "line")), 5u);
    yyjson_doc_free(doc);
    const std::string xml = read_xml();
    EXPECT_NE(xml.find("<failure "), std::string::npos) << xml;
    EXPECT_NE(xml.find("tb.sv:5"), std::string::npos) << xml;
  }

  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, InitRegCliAndPlusargEndToEnd) {
  const auto dir =
      std::filesystem::temp_directory_path() / ("svpp_cli_initreg_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const auto sv_path = dir / "design.sv";
  const auto cfg_path = dir / "initreg.cfg";
  const auto bad_cfg = dir / "bad.cfg";

  {
    std::ofstream out(sv_path);
    out << R"sv(
module dut_blk;
  logic         flag1;
  logic [31:0]  reg32;
  logic [127:0] reg128;
  logic [15:0]  mem [0:1][0:1];
  logic [7:0]   preset = 8'hA5;
  wire  [7:0]   float_w;
endmodule

module tb_probe;
  logic [15:0] probe_reg;
endmodule

module top;
  dut_blk  u_dut();
  tb_probe u_probe();

  initial begin
    $display("DUT=%b|%08x|%032x|%04x|%04x UNK=%0d,%0d,%0d,%0d KEEP=%02x|%b PROBE_UNK=%0d",
             u_dut.flag1, u_dut.reg32, u_dut.reg128, u_dut.mem[0][1], u_dut.mem[1][0],
             $isunknown(u_dut.flag1), $isunknown(u_dut.reg32), $isunknown(u_dut.reg128),
             $isunknown(u_dut.mem[1][0]), u_dut.preset, u_dut.float_w,
             $isunknown(u_probe.probe_reg));
    $finish;
  end
endmodule
)sv";
  }
  {
    std::ofstream out(cfg_path);
    out << "# Exclude testbench probe module\n"
        << "module tb_probe noinit\n";
  }
  {
    std::ofstream out(bad_cfg);
    out << "instance top.u_dut invalid_mode\n";
  }

  // 1. CLI flags invocation.
  const auto cli_run =
      RunSvpp({"--initreg", "random", "--initreg-seed", "42", "--initreg-config",
               cfg_path.string(), sv_path.string()});
  ASSERT_EQ(cli_run.exit_code, 0) << cli_run.output;
  EXPECT_NE(cli_run.output.find("UNK=0,0,0,0 KEEP=a5|zzzzzzzz PROBE_UNK=1\n"), std::string::npos)
      << cli_run.output;

  // 2. Plusargs invocation produces bit-identical output.
  const auto pa_run =
      RunSvpp({"+initreg+random", "+initreg+seed+42", "+initreg+config+" + cfg_path.string(),
               sv_path.string()});
  ASSERT_EQ(pa_run.exit_code, 0) << pa_run.output;
  EXPECT_EQ(pa_run.output, cli_run.output);

  // 3. CLI flag overrides plusarg (`--initreg 0` overrides `+initreg+1`).
  const auto prec_run = RunSvpp({"--initreg", "0", "+initreg+1", sv_path.string()});
  ASSERT_EQ(prec_run.exit_code, 0) << prec_run.output;
  EXPECT_NE(prec_run.output.find(
                "DUT=0|00000000|00000000000000000000000000000000|0000|0000 UNK=0,0,0,0 "
                "KEEP=a5|zzzzzzzz PROBE_UNK=0\n"),
            std::string::npos)
      << prec_run.output;

  // 4. Fail closed with exit code 3 on missing config, malformed config, and invalid mode.
  const auto miss_run =
      RunSvpp({"--initreg-config", (dir / "missing.cfg").string(), sv_path.string()});
  EXPECT_EQ(miss_run.exit_code, 3) << miss_run.output;

  const auto bad_cfg_run = RunSvpp({"--initreg-config", bad_cfg.string(), sv_path.string()});
  EXPECT_EQ(bad_cfg_run.exit_code, 3) << bad_cfg_run.output;

  const auto bad_mode_run = RunSvpp({"--initreg", "bogus", sv_path.string()});
  EXPECT_EQ(bad_mode_run.exit_code, 3) << bad_mode_run.output;

  // 5. Compat `+vcs+initreg+*` aliases (0, 1, random, numeric seed, config+<path>, and `-f`).
  const auto compat_zero = RunSvpp({"+vcs+initreg+0", sv_path.string()});
  ASSERT_EQ(compat_zero.exit_code, 0) << compat_zero.output;
  EXPECT_NE(compat_zero.output.find(
                "DUT=0|00000000|00000000000000000000000000000000|0000|0000 UNK=0,0,0,0 "
                "KEEP=a5|zzzzzzzz PROBE_UNK=0\n"),
            std::string::npos)
      << compat_zero.output;

  const auto compat_one = RunSvpp({"+vcs+initreg+1", sv_path.string()});
  ASSERT_EQ(compat_one.exit_code, 0) << compat_one.output;
  EXPECT_NE(compat_one.output.find(
                "DUT=1|ffffffff|ffffffffffffffffffffffffffffffff|ffff|ffff UNK=0,0,0,0 "
                "KEEP=a5|zzzzzzzz PROBE_UNK=0\n"),
            std::string::npos)
      << compat_one.output;

  const auto compat_rand_seed_cfg = RunSvpp(
      {"+vcs+initreg+random", "+vcs+initreg+42", "+vcs+initreg+config+" + cfg_path.string(),
       sv_path.string()});
  ASSERT_EQ(compat_rand_seed_cfg.exit_code, 0) << compat_rand_seed_cfg.output;
  EXPECT_EQ(compat_rand_seed_cfg.output, cli_run.output);

  // Numeric seed alone (without a config file) activates deterministic random init with that seed.
  const auto cli_rand_no_cfg =
      RunSvpp({"--initreg", "random", "--initreg-seed", "42", sv_path.string()});
  ASSERT_EQ(cli_rand_no_cfg.exit_code, 0) << cli_rand_no_cfg.output;
  const auto compat_seed_only = RunSvpp({"+vcs+initreg+42", sv_path.string()});
  ASSERT_EQ(compat_seed_only.exit_code, 0) << compat_seed_only.output;
  EXPECT_EQ(compat_seed_only.output, cli_rand_no_cfg.output);

  // Numeric seed paired with `+vcs+initreg+config+<file>` in EITHER order leaves unmentioned
  // scopes at `kNone` (X) while initializing mentioned scopes with that seed.
  const auto scoped_cfg = dir / "scoped_dut_random.cfg";
  {
    std::ofstream out(scoped_cfg);
    out << "module dut_blk random\n";
  }
  const auto compat_seed_then_cfg = RunSvpp(
      {"+vcs+initreg+42", "+vcs+initreg+config+" + scoped_cfg.string(), sv_path.string()});
  ASSERT_EQ(compat_seed_then_cfg.exit_code, 0) << compat_seed_then_cfg.output;
  EXPECT_EQ(compat_seed_then_cfg.output, cli_run.output);

  const auto compat_cfg_then_seed = RunSvpp(
      {"+vcs+initreg+config+" + scoped_cfg.string(), "+vcs+initreg+42", sv_path.string()});
  ASSERT_EQ(compat_cfg_then_seed.exit_code, 0) << compat_cfg_then_seed.output;
  EXPECT_EQ(compat_cfg_then_seed.output, cli_run.output);

  // With `cfg_path` (which only excludes `tb_probe` and has no `default` rule), pairing a numeric
  // seed + config without an explicit mode leaves unmentioned `dut_blk` at X (`kNone`).
  const auto compat_unmentioned_x =
      RunSvpp({"+vcs+initreg+42", "+vcs+initreg+config+" + cfg_path.string(), sv_path.string()});
  ASSERT_EQ(compat_unmentioned_x.exit_code, 0) << compat_unmentioned_x.output;
  EXPECT_NE(compat_unmentioned_x.output.find("UNK=1,1,1,1 KEEP=a5|zzzzzzzz PROBE_UNK=1\n"),
            std::string::npos)
      << compat_unmentioned_x.output;

  // Compat aliases inside `-f` filelist work identically.
  const auto fl_path = dir / "initreg.f";
  {
    std::ofstream out(fl_path);
    out << "+vcs+initreg+random\n"
        << "+vcs+initreg+42\n"
        << "+vcs+initreg+config+" << cfg_path.string() << "\n"
        << sv_path.string() << "\n";
  }
  const auto compat_fl = RunSvpp({"-f", fl_path.string()});
  ASSERT_EQ(compat_fl.exit_code, 0) << compat_fl.output;
  EXPECT_EQ(compat_fl.output, cli_run.output);

  // Malformed `+vcs+initreg+` fails closed with exit code 3.
  const auto compat_bad = RunSvpp({"+vcs+initreg+bogus", sv_path.string()});
  EXPECT_EQ(compat_bad.exit_code, 3) << compat_bad.output;

  const auto compat_empty_cfg = RunSvpp({"+vcs+initreg+config+", sv_path.string()});
  EXPECT_EQ(compat_empty_cfg.exit_code, 3) << compat_empty_cfg.output;

  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, DpiExportStubOutFlagEmitsCompilableCFile) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_cli_dpi_export_stub_out";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto sv_path = dir / "dpi_exp.sv";
  const auto stub_c = dir / "out" / "dpi_stubs.c";
  const auto stub_obj = dir / "out" / "dpi_stubs.o";
  const auto lib_dir = dir / "work_libs";
  const auto elab_snap = dir / "top.svppsnap";
  const auto elab_stub_c = dir / "elab_stubs.c";

  {
    std::ofstream out(sv_path);
    out << R"sv(
module top;
  export "DPI-C" function sv_add_pair;
  function int sv_add_pair(input int a, input int b);
    return a + b;
  endfunction

  export "DPI-C" task sv_tick_task;
  task sv_tick_task(input int n, output int res);
    #1;
    res = n * 2;
  endtask

  initial begin
    $finish;
  end
endmodule
)sv";
  }

  // 1. Direct compile-only (`-c`) with `--dpi-export-stub-out <out.c>`.
  const auto comp_run =
      RunSvpp({"-c", "--dpi-export-stub-out", stub_c.string(), sv_path.string()});
  ASSERT_EQ(comp_run.exit_code, 0) << comp_run.output;
  ASSERT_TRUE(std::filesystem::exists(stub_c));
  EXPECT_GT(std::filesystem::file_size(stub_c), 0u);

  {
    std::ifstream ifs(stub_c);
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string src = ss.str();
    EXPECT_NE(src.find("sv_add_pair"), std::string::npos);
    EXPECT_NE(src.find("sv_tick_task"), std::string::npos);
  }

  // Verify the emitted standalone C file compiles cleanly with host `cc` (zero external headers).
  const std::string cc_cmd = "cc -c -Wall -Wextra -Werror \"" + stub_c.string() + "\" -o \"" +
                             stub_obj.string() + "\"";
  EXPECT_EQ(std::system(cc_cmd.c_str()), 0) << "Failed compiling generated stub: " << cc_cmd;
  EXPECT_TRUE(std::filesystem::exists(stub_obj));

  // 2. 3-step `svpp analyze` + `svpp elaborate --dpi-export-stub-out <elab_stub.c>`.
  const auto an_run = RunSvpp({"analyze", "--lib-dir", lib_dir.string(), sv_path.string()});
  ASSERT_EQ(an_run.exit_code, 0) << an_run.output;
  const auto el_run =
      RunSvpp({"elaborate", "-top", "top", "--lib-dir", lib_dir.string(), "-o", elab_snap.string(),
               "--dpi-export-stub-out", elab_stub_c.string()});
  ASSERT_EQ(el_run.exit_code, 0) << el_run.output;
  ASSERT_TRUE(std::filesystem::exists(elab_stub_c));
  EXPECT_GT(std::filesystem::file_size(elab_stub_c), 0u);

  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, IrCacheWriteFailureEmitsStderrWarning) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_cli_ircache_warn";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto sv_path = dir / "simple.sv";
  const auto lib_dir = dir / "work_libs";
  const auto snap_path = dir / "top.svppsnap";
  const auto blocking_cache_dir = dir / "top.svppsnap.ircache";

  {
    std::ofstream out(sv_path);
    out << "module top; logic a = 0; initial begin #5 a = 1; $finish; end endmodule\n";
  }
  // Place a non-empty directory at `<snap>.ircache` so atomic cache rename fails on POSIX.
  std::filesystem::create_directories(blocking_cache_dir);
  {
    std::ofstream keep(blocking_cache_dir / "blocker.txt");
    keep << "block";
  }

  const auto an_run = RunSvpp({"analyze", "--lib-dir", lib_dir.string(), sv_path.string()});
  ASSERT_EQ(an_run.exit_code, 0) << an_run.output;

  const auto el_run = RunSvpp(
      {"elaborate", "-top", "top", "--lib-dir", lib_dir.string(), "-o", snap_path.string()});
  ASSERT_EQ(el_run.exit_code, 0) << el_run.output;
  EXPECT_NE(el_run.output.find("warning: failed to write binary IR cache"), std::string::npos)
      << el_run.output;

  std::filesystem::remove_all(dir);
}

TEST(SvppCliTest, MemProfileAndSerialTopHeartbeatsEmitTelemetry) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_cli_mem_serial_profile";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto sv_path = dir / "prof.sv";
  {
    std::ofstream out(sv_path);
    out << R"sv(
module top;
  class Box;
    int v;
  endclass
  logic clk = 0;
  logic [7:0] cnt = 0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 8'd1;
  initial begin
    automatic Box b = new();
    b.v = 7;
    repeat (4) @(posedge clk);
    $finish;
  end
endmodule
)sv";
  }

  const auto run_pa = RunSvpp({"+svpp+mem_profile", "+svpp+serial_top", sv_path.string()});
  ASSERT_EQ(run_pa.exit_code, 0) << run_pa.output;
  EXPECT_NE(run_pa.output.find("[svpp mem]"), std::string::npos) << run_pa.output;
  EXPECT_NE(run_pa.output.find("hvl_heap_bytes="), std::string::npos) << run_pa.output;
  EXPECT_NE(run_pa.output.find("rss_mb="), std::string::npos) << run_pa.output;
  EXPECT_NE(run_pa.output.find("[svpp serial-top]"), std::string::npos) << run_pa.output;
  EXPECT_NE(run_pa.output.find("top_procs="), std::string::npos) << run_pa.output;

  std::filesystem::remove_all(dir);
}

}  // namespace
