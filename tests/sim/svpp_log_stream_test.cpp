/// @file svpp_log_stream_test.cpp
/// @brief Tests for Architecture 1 streaming runtime logs: `RunOptions::stdout_sink`,
///        `stdout_flush_sink`, `capture_stdout = false`, `$fflush`, DPI-C pre-call flush,
///        `StreamingUvmReportTracker`, `StreamingLogWriter`, and CLI end-to-end streaming.

#include <gtest/gtest.h>
#include <yyjson.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "cli_cov_uvm.hpp"
#include "cli_log.hpp"
#include "cli_log_stream.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Logic4;
using svpp::Result;
using svpp::frontend::CompileOptions;
using svpp::frontend::CompileString;
using svpp::ir::SimDesign;
using svpp::ir::SimSubprogram;
using svpp::sim::DpiArgVal;
using svpp::sim::DpiDispatcher;
using svpp::sim::Kernel;
using svpp::sim::PhaseHook;
using svpp::sim::RunOptions;

SimDesign CompileSv(std::string_view src) {
  auto res = CompileString("stream_test.sv", std::string(src), CompileOptions{});
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  return std::move(*res);
}

struct CliProcessResult {
  int exit_code = -1;
  std::string stdout_text;
  std::string stderr_text;
};

std::filesystem::path MakeTempDir(std::string_view prefix) {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto dir =
      std::filesystem::temp_directory_path() / (std::string(prefix) + "_" + std::to_string(stamp));
  std::filesystem::create_directories(dir);
  return dir;
}

void WriteTextFile(const std::filesystem::path& path, std::string_view content) {
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(ofs.is_open()) << "cannot create " << path;
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
  ASSERT_TRUE(ofs.good());
}

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  EXPECT_TRUE(ifs.is_open()) << "cannot open " << path;
  return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

#ifndef _WIN32
CliProcessResult RunCli(const std::vector<std::string>& args) {
  CliProcessResult out;
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
    return out;
  }

  posix_spawn_file_actions_t actions;
  ::posix_spawn_file_actions_init(&actions);
  ::posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
  ::posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);
  ::posix_spawn_file_actions_addclose(&actions, out_pipe[0]);
  ::posix_spawn_file_actions_addclose(&actions, out_pipe[1]);
  ::posix_spawn_file_actions_addclose(&actions, err_pipe[0]);
  ::posix_spawn_file_actions_addclose(&actions, err_pipe[1]);

  std::vector<std::string> owned;
  owned.reserve(args.size() + 1u);
  owned.emplace_back(SVPP_CLI_BIN_PATH);
  for (const auto& a : args) {
    owned.push_back(a);
  }
  std::vector<char*> argv;
  argv.reserve(owned.size() + 1u);
  for (auto& s : owned) {
    argv.push_back(s.data());
  }
  argv.push_back(nullptr);

  pid_t pid = -1;
  const int rc = ::posix_spawn(&pid, SVPP_CLI_BIN_PATH, &actions, nullptr, argv.data(), environ);
  ::posix_spawn_file_actions_destroy(&actions);
  ::close(out_pipe[1]);
  ::close(err_pipe[1]);
  if (rc != 0) {
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    return out;
  }

  auto drain = [](int fd, std::string& dst) {
    char buf[4096];
    for (;;) {
      const ssize_t n = ::read(fd, buf, sizeof(buf));
      if (n <= 0) {
        break;
      }
      dst.append(buf, static_cast<size_t>(n));
    }
  };
  std::thread t_err([&]() { drain(err_pipe[0], out.stderr_text); });
  drain(out_pipe[0], out.stdout_text);
  t_err.join();
  ::close(out_pipe[0]);
  ::close(err_pipe[0]);

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  out.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return out;
}
#endif

TEST(LogStreamTest, KernelLiveStreamingDuringSimAndCaptureFalseEmpty) {
  constexpr std::string_view kSv = R"(
module top;
  int v;
  initial begin
    v = 1;
    $monitor("MON t=%0t v=%0d", $time, v);
    $write("PART_A");
    $display(" PART_B t=%0t", $time);
    $strobe("STROBE t=%0t v=%0d", $time, v);
    #5;
    v = 2;
    $display("MID t=%0t v=%0d", $time, v);
    #5;
    $display("END t=%0t", $time);
    $finish;
  end
endmodule
)";
  const SimDesign design = CompileSv(kSv);

  struct MidSimHook final : PhaseHook {
    const std::string& streamed;
    std::string at_t0;
    std::string at_t5;
    explicit MidSimHook(const std::string& s) : streamed(s) {}
    void OnPostponed(uint64_t time, const svpp::StateBuffer&) override {
      if (time == 0u) {
        at_t0 = streamed;
      } else if (time == 5u) {
        at_t5 = streamed;
      }
    }
  };

  // Run 1: capture_stdout = true + stdout_sink (live streaming + exact parity).
  std::string streamed_captured;
  uint64_t flush_count_1 = 0u;
  RunOptions opts1;
  opts1.capture_stdout = true;
  opts1.stdout_sink = [&](std::string_view chunk) { streamed_captured.append(chunk); };
  opts1.stdout_flush_sink = [&]() { ++flush_count_1; };

  MidSimHook hook1(streamed_captured);
  Kernel k1(design, opts1);
  k1.SetPhaseHook(&hook1);
  auto res1 = k1.Run();
  ASSERT_TRUE(res1.has_value()) << res1.error().Format();

  EXPECT_EQ(streamed_captured, res1->stdout_text);
  EXPECT_GE(flush_count_1, 1u);
  // Live delivery before later simulation timestamps completed!
  EXPECT_NE(hook1.at_t0.find("PART_A PART_B t=0"), std::string::npos);
  EXPECT_NE(hook1.at_t0.find("STROBE t=0 v=1"), std::string::npos);
  EXPECT_NE(hook1.at_t0.find("MON t=0 v=1"), std::string::npos);
  EXPECT_EQ(hook1.at_t0.find("MID t=5"), std::string::npos);
  EXPECT_NE(hook1.at_t5.find("MID t=5 v=2"), std::string::npos);
  EXPECT_EQ(hook1.at_t5.find("END t=10"), std::string::npos);

  // Run 2: capture_stdout = false + stdout_sink (zero stdout_buf accumulation).
  std::string streamed_uncaptured;
  uint64_t flush_count_2 = 0u;
  RunOptions opts2;
  opts2.capture_stdout = false;
  opts2.stdout_sink = [&](std::string_view chunk) { streamed_uncaptured.append(chunk); };
  opts2.stdout_flush_sink = [&]() { ++flush_count_2; };

  Kernel k2(design, opts2);
  auto res2 = k2.Run();
  ASSERT_TRUE(res2.has_value()) << res2.error().Format();

  EXPECT_TRUE(res2->stdout_text.empty());
  EXPECT_TRUE(k2.StdoutText().empty());
  EXPECT_EQ(streamed_uncaptured, res1->stdout_text);
  EXPECT_GE(flush_count_2, 1u);
}

TEST(LogStreamTest, FflushTriggersStdoutFlushSink) {
  constexpr std::string_view kSv = R"(
module top;
  initial begin
    $write("CHUNK1");
    $fflush();
    $write("|CHUNK2");
    $fflush(32'h8000_0001);
    $write("|CHUNK3\n");
    $fflush(1);
    $finish;
  end
endmodule
)";
  const SimDesign design = CompileSv(kSv);

  std::string live_buf;
  std::vector<std::string> snapshots_on_flush;
  RunOptions opts;
  opts.capture_stdout = false;
  opts.stdout_sink = [&](std::string_view chunk) { live_buf.append(chunk); };
  opts.stdout_flush_sink = [&]() { snapshots_on_flush.push_back(live_buf); };

  Kernel kernel(design, opts);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_TRUE(res->stdout_text.empty());
  EXPECT_EQ(live_buf, "CHUNK1|CHUNK2|CHUNK3\n");
  ASSERT_GE(snapshots_on_flush.size(), 3u);
  EXPECT_EQ(snapshots_on_flush[0], "CHUNK1");
  EXPECT_EQ(snapshots_on_flush[1], "CHUNK1|CHUNK2");
  EXPECT_EQ(snapshots_on_flush[2], "CHUNK1|CHUNK2|CHUNK3\n");
}

TEST(LogStreamTest, DpiImportFlushesStdoutBeforeNativeCall) {
  constexpr std::string_view kSv = R"(
module top;
  import "DPI-C" function int c_probe(input int x);
  int r;
  initial begin
    $display("BEFORE_DPI");
    r = c_probe(41);
    $display("AFTER_DPI r=%0d", r);
    $finish;
  end
endmodule
)";
  const SimDesign design = CompileSv(kSv);

  std::string live_buf;
  std::string flushed_buf;
  std::string seen_inside_dpi;
  uint64_t flush_calls_before_dpi = 0u;

  struct ProbeDpiDispatcher final : DpiDispatcher {
    std::string& flushed_buf;
    std::string& seen_inside_dpi;
    uint64_t& flush_calls;
    uint64_t& flush_calls_before_dpi;
    ProbeDpiDispatcher(std::string& fb, std::string& seen, uint64_t& fc, uint64_t& fcbd)
        : flushed_buf(fb), seen_inside_dpi(seen), flush_calls(fc), flush_calls_before_dpi(fcbd) {}

    Result<DpiArgVal> CallImport(const SimSubprogram&, std::string_view,
                                 std::vector<DpiArgVal>& args) override {
      seen_inside_dpi = flushed_buf;
      flush_calls_before_dpi = flush_calls;
      const uint64_t x = args.empty() ? 0u : args[0].bits.ToU64().value_or(0u);
      DpiArgVal ret;
      ret.bits = Logic4::FromU64(32, x + 1u, true);
      return ret;
    }
  };

  uint64_t flush_calls = 0u;
  RunOptions opts;
  opts.capture_stdout = false;
  opts.stdout_sink = [&](std::string_view chunk) { live_buf.append(chunk); };
  opts.stdout_flush_sink = [&]() {
    ++flush_calls;
    flushed_buf = live_buf;
  };

  ProbeDpiDispatcher dpi(flushed_buf, seen_inside_dpi, flush_calls, flush_calls_before_dpi);
  Kernel kernel(design, opts);
  kernel.SetDpiDispatcher(&dpi);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_GE(flush_calls_before_dpi, 1u);
  EXPECT_EQ(seen_inside_dpi, "BEFORE_DPI\n");
  EXPECT_EQ(flushed_buf, "BEFORE_DPI\nAFTER_DPI r=42\n");
}

TEST(LogStreamTest, StreamingUvmReportTrackerParityWithHasUvmReportErrors) {
  const std::vector<std::pair<std::string, bool>> cases = {
      {"", false},
      {"normal line 1\nnormal line 2\n", false},
      {"--- UVM Report Summary ---\nUVM_INFO :    4\nUVM_WARNING : 0\nUVM_ERROR :   0\n"
       "UVM_FATAL :   0\n** Report counts by id\n",
       false},
      {"--- UVM Report Summary ---\nUVM_INFO : 2\nUVM_ERROR : 1\nUVM_FATAL : 0\n"
       "** Report counts by id\n",
       true},
      {"--- UVM Report Summary ---\nUVM_INFO : 2\nUVM_ERROR : 0\nUVM_FATAL : 3\n"
       "** Report counts by id\n",
       true},
      {"UVM_ERROR @ 10: uvm_test_top [BAD] mismatch\n", true},
      {"UVM_FATAL @ 20: uvm_test_top [BOOM] fatal\n", true},
      {"UVM_ERROR : 0\n", false},
      {"UVM_FATAL : 0\n", false},
      {"UVM_ERROR @ 10: caught_and_demoted\n--- UVM Report Summary ---\nUVM_ERROR : 0\n"
       "UVM_FATAL : 0\n** Report counts by id\n",
       false},
      {"--- UVM Report Summary ---\nUVM_ERROR : 1\n** Report counts by id\n"
       "--- UVM Report Summary ---\nUVM_ERROR : 0\n** Report counts by id\n",
       false},
      {"--- UVM Report Summary ---\nUVM_ERROR : 0\n** Report counts by id\nUVM_ERROR : 5\n", false},
      {"UVM_ERROR @ 50: trailing_without_newline", true},
      {"--- UVM Report Summary ---", false},
      {"--- UVM Report Summary ---\nUVM_ERROR : 2", true},
      {std::string(70000u, 'X') + "\n--- UVM Report Summary ---\nUVM_ERROR : 1\n", true},
  };

  const std::vector<size_t> chunk_sizes = {0u, 1u, 3u, 7u, 13u, 64u};
  for (const auto& [text, expected] : cases) {
    EXPECT_EQ(svpp::cli::HasUvmReportErrors(text), expected) << "ref mismatch for: " << text;
    for (size_t csz : chunk_sizes) {
      svpp::cli::StreamingUvmReportTracker tracker;
      if (csz == 0u) {
        tracker.Feed(text);
      } else {
        for (size_t pos = 0u; pos < text.size(); pos += csz) {
          tracker.Feed(std::string_view(text).substr(pos, std::min(csz, text.size() - pos)));
        }
      }
      EXPECT_EQ(tracker.HasErrors(), expected) << "pre-Finish mismatch (chunk=" << csz << ")";
      tracker.Finish();
      EXPECT_EQ(tracker.HasErrors(), expected) << "post-Finish mismatch (chunk=" << csz << ")";
    }
  }
}

TEST(LogStreamTest, StreamingLogWriterBufferingModesAndLogTee) {
  const auto tmp_dir = MakeTempDir("svpp_log_writer_test");
  const auto out_path = tmp_dir / "out.txt";
  const auto log_path = tmp_dir / "tee.log";

  // 1. Interactive mode: flushes on every newline.
  {
    svpp::cli::CliLogTee log_tee;
    ASSERT_TRUE(log_tee.Open(log_path).has_value());
    std::FILE* fp = std::fopen(out_path.string().c_str(), "wb");
    ASSERT_NE(fp, nullptr);
    {
      svpp::cli::StreamingLogWriter writer(/*to_stdout=*/true, /*tee_to_log=*/true, fp,
                                           /*interactive_override=*/true);
      writer.Write("line1\n");
      EXPECT_EQ(writer.FlushCount(), 1u);
      writer.Write("part");
      EXPECT_EQ(writer.FlushCount(), 1u);
      writer.Write("_done\n");
      EXPECT_EQ(writer.FlushCount(), 2u);
      writer.Finish();
    }
    std::fclose(fp);
    ASSERT_TRUE(log_tee.Close().has_value());
    EXPECT_EQ(ReadTextFile(out_path), "line1\npart_done\n");
    EXPECT_EQ(ReadTextFile(log_path), "line1\npart_done\n");
  }

  // 2. Piped mode: also flushes on every newline (with 64 KiB cap for newline-less lines).
  {
    svpp::cli::CliLogTee log_tee;
    ASSERT_TRUE(log_tee.Open(log_path).has_value());
    std::FILE* fp = std::fopen(out_path.string().c_str(), "wb");
    ASSERT_NE(fp, nullptr);
    std::string expected;
    {
      svpp::cli::StreamingLogWriter writer(/*to_stdout=*/true, /*tee_to_log=*/true, fp,
                                           /*interactive_override=*/false);
      writer.Write("small_a\n");
      EXPECT_EQ(writer.FlushCount(), 1u);
      EXPECT_EQ(ReadTextFile(log_path), "small_a\n");

      writer.Write("partial_chunk");
      EXPECT_EQ(writer.FlushCount(), 1u);
      writer.Write("_done\n");
      EXPECT_EQ(writer.FlushCount(), 2u);
      expected += "small_a\npartial_chunk_done\n";
      EXPECT_EQ(ReadTextFile(log_path), expected);

      const std::string huge_no_nl(70000u, 'B');
      writer.Write(huge_no_nl);
      expected += huge_no_nl;
      EXPECT_EQ(writer.FlushCount(), 3u);  // Flushed at >= 64 KiB block cap!

      writer.Write("tail_no_nl");
      expected += "tail_no_nl";
      EXPECT_EQ(writer.FlushCount(), 3u);
      writer.Finish();
      EXPECT_EQ(writer.FlushCount(), 4u);
    }
    std::fclose(fp);
    ASSERT_TRUE(log_tee.Close().has_value());
    EXPECT_EQ(ReadTextFile(out_path), expected);
    EXPECT_EQ(ReadTextFile(log_path), expected);
  }

  // 3. Direct CliLogTee::Append flushes immediately on newline before Close().
  {
    const auto tee_direct = tmp_dir / "direct.log";
    svpp::cli::CliLogTee log_tee;
    ASSERT_TRUE(log_tee.Open(tee_direct).has_value());
    log_tee.Append("direct_line_1\n");
    EXPECT_EQ(ReadTextFile(tee_direct), "direct_line_1\n");
    log_tee.Append("direct_line_2\n");
    EXPECT_EQ(ReadTextFile(tee_direct), "direct_line_1\ndirect_line_2\n");
    ASSERT_TRUE(log_tee.Close().has_value());
  }

  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
}

#ifndef _WIN32
TEST(LogStreamTest, CliEndToEndStreamingRunSimulateJsonJunitAndUvmExitCode) {
  const auto tmp_dir = MakeTempDir("svpp_cli_stream_test");
  const auto pass_sv = tmp_dir / "pass.sv";
  const auto uvm_err_sv = tmp_dir / "uvm_err.sv";
  const auto uvm_ok_sv = tmp_dir / "uvm_ok.sv";

  WriteTextFile(pass_sv, R"(
module top;
  initial begin
    $display("STREAM_LINE_1");
    #5;
    $display("STREAM_LINE_2");
    $finish;
  end
endmodule
)");
  WriteTextFile(uvm_err_sv, R"(
module top;
  initial begin
    $display("--- UVM Report Summary ---");
    $display("UVM_INFO :    1");
    $display("UVM_ERROR :   1");
    $display("UVM_FATAL :   0");
    $display("** Report counts by id");
    $finish;
  end
endmodule
)");
  WriteTextFile(uvm_ok_sv, R"(
module top;
  initial begin
    $display("--- UVM Report Summary ---");
    $display("UVM_INFO :    1");
    $display("UVM_ERROR :   0");
    $display("UVM_FATAL :   0");
    $display("** Report counts by id");
    $finish;
  end
endmodule
)");

  const std::string expected_pass = "STREAM_LINE_1\nSTREAM_LINE_2\n";

  // 1. Direct 1-step run with logfile tee: exact output once, zero duplication.
  const auto log1 = tmp_dir / "run1.log";
  const auto r1 = RunCli({pass_sv.string(), "-l", log1.string()});
  EXPECT_EQ(r1.exit_code, 0) << r1.stderr_text;
  EXPECT_EQ(r1.stdout_text, expected_pass);
  EXPECT_EQ(ReadTextFile(log1), expected_pass);

  // 2. 3-step analyze -> elaborate -> simulate: exact output once, zero duplication.
  const auto lib_dir = tmp_dir / "work_lib";
  const auto snap_path = tmp_dir / "top.svppsnap";
  const auto log2 = tmp_dir / "sim2.log";
  ASSERT_EQ(RunCli({"analyze", "--lib-dir", lib_dir.string(), pass_sv.string()}).exit_code, 0);
  ASSERT_EQ(
      RunCli({"elaborate", "--lib-dir", lib_dir.string(), "-top", "top", "-o", snap_path.string()})
          .exit_code,
      0);
  const auto r2 = RunCli({"simulate", snap_path.string(), "-l", log2.string()});
  EXPECT_EQ(r2.exit_code, 0) << r2.stderr_text;
  EXPECT_EQ(r2.stdout_text, expected_pass);
  EXPECT_EQ(ReadTextFile(log2), expected_pass);

  // 3. --json preserves frozen svpp.run/1 schema without raw streamed stdout prefix.
  const auto r_json = RunCli({"--json", pass_sv.string()});
  EXPECT_EQ(r_json.exit_code, 0) << r_json.stderr_text;
  yyjson_doc* jdoc = yyjson_read(r_json.stdout_text.data(), r_json.stdout_text.size(), 0);
  ASSERT_NE(jdoc, nullptr) << "invalid JSON output: " << r_json.stdout_text;
  yyjson_val* jroot = yyjson_doc_get_root(jdoc);
  yyjson_val* jschema = yyjson_obj_get(jroot, "schema");
  yyjson_val* jstdout = yyjson_obj_get(jroot, "stdout");
  ASSERT_NE(jschema, nullptr);
  ASSERT_NE(jstdout, nullptr);
  EXPECT_STREQ(yyjson_get_str(jschema), "svpp.run/1");
  EXPECT_EQ(std::string_view(yyjson_get_str(jstdout)), expected_pass);
  yyjson_doc_free(jdoc);

  // 4. --junit streams stdout once AND populates <system-out> in JUnit XML.
  const auto junit_xml = tmp_dir / "report.xml";
  const auto r_junit = RunCli({"--junit", junit_xml.string(), pass_sv.string()});
  EXPECT_EQ(r_junit.exit_code, 0) << r_junit.stderr_text;
  EXPECT_EQ(r_junit.stdout_text, expected_pass);
  const std::string xml_text = ReadTextFile(junit_xml);
  EXPECT_NE(xml_text.find("<system-out>STREAM_LINE_1\nSTREAM_LINE_2\n</system-out>"),
            std::string::npos)
      << xml_text;

  // 5. Streaming with capture_stdout = false preserves UVM error exit codes (both 1-step & sim).
  const auto r_uvm_err = RunCli({uvm_err_sv.string()});
  EXPECT_EQ(r_uvm_err.exit_code, 2);
  EXPECT_NE(r_uvm_err.stdout_text.find("UVM_ERROR :   1"), std::string::npos);
  // Ensure no duplicate summary emitted.
  EXPECT_EQ(r_uvm_err.stdout_text.find("--- UVM Report Summary ---"),
            r_uvm_err.stdout_text.rfind("--- UVM Report Summary ---"));

  const auto r_uvm_ok = RunCli({uvm_ok_sv.string()});
  EXPECT_EQ(r_uvm_ok.exit_code, 0);

  const auto err_lib_dir = tmp_dir / "err_work_lib";
  const auto err_snap = tmp_dir / "uvm_err.svppsnap";
  ASSERT_EQ(RunCli({"analyze", "--lib-dir", err_lib_dir.string(), uvm_err_sv.string()}).exit_code,
            0);
  ASSERT_EQ(RunCli({"elaborate", "--lib-dir", err_lib_dir.string(), "-top", "top", "-o",
                    err_snap.string()})
                .exit_code,
            0);
  const auto r_sim_err = RunCli({"simulate", err_snap.string()});
  EXPECT_EQ(r_sim_err.exit_code, 2);
  EXPECT_EQ(r_sim_err.stdout_text.find("--- UVM Report Summary ---"),
            r_sim_err.stdout_text.rfind("--- UVM Report Summary ---"));

  // 6. --diag-format=json with runtime error after $display must emit valid JSON on stdout
  //    (no raw streamed $display prefix corrupting structured diagnostics).
  const auto rt_err_sv = tmp_dir / "rt_err.sv";
  WriteTextFile(rt_err_sv, R"(
module top;
  import "DPI-C" function int missing_dpi_fn(input int x);
  int r;
  initial begin
    $display("BEFORE_RUNTIME_ERR");
    r = missing_dpi_fn(1);
    $finish;
  end
endmodule
)");
  const auto r_df_json = RunCli({"--diag-format=json", rt_err_sv.string()});
  EXPECT_NE(r_df_json.exit_code, 0);
  EXPECT_EQ(r_df_json.stdout_text.find("BEFORE_RUNTIME_ERR"), std::string::npos)
      << r_df_json.stdout_text;
  yyjson_doc* df_doc = yyjson_read(r_df_json.stdout_text.data(), r_df_json.stdout_text.size(), 0);
  ASSERT_NE(df_doc, nullptr) << "corrupted JSON on --diag-format=json runtime error: "
                             << r_df_json.stdout_text;
  yyjson_doc_free(df_doc);

  const auto rt_lib_dir = tmp_dir / "rt_work_lib";
  const auto rt_snap = tmp_dir / "rt_err.svppsnap";
  ASSERT_EQ(RunCli({"analyze", "--lib-dir", rt_lib_dir.string(), rt_err_sv.string()}).exit_code, 0);
  ASSERT_EQ(
      RunCli({"elaborate", "--lib-dir", rt_lib_dir.string(), "-top", "top", "-o", rt_snap.string()})
          .exit_code,
      0);
  const auto r_sim_df_json = RunCli({"simulate", "--diag-format=json", rt_snap.string()});
  EXPECT_NE(r_sim_df_json.exit_code, 0);
  EXPECT_EQ(r_sim_df_json.stdout_text.find("BEFORE_RUNTIME_ERR"), std::string::npos)
      << r_sim_df_json.stdout_text;
  yyjson_doc* sim_df_doc =
      yyjson_read(r_sim_df_json.stdout_text.data(), r_sim_df_json.stdout_text.size(), 0);
  ASSERT_NE(sim_df_doc, nullptr) << "corrupted JSON on simulate --diag-format=json runtime error: "
                                 << r_sim_df_json.stdout_text;
  yyjson_doc_free(sim_df_doc);

  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
}
#endif

}  // namespace
