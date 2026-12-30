#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace svpp::sim {
namespace {

struct CmdOutput {
  int exit_code = -1;
  bool exited_normally = false;
  std::string output;
};

CmdOutput RunSvppCli(const std::vector<std::string>& args) {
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
  res.exited_normally = WIFEXITED(status);
  res.exit_code = res.exited_normally ? WEXITSTATUS(status) : -1;
  return res;
}

std::string ReadWholeFile(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

TEST(RuntimeSafetyTest, InfiniteWhileLoopWatchdog) {
  const auto design = frontend::CompileString("inf_while.sv", R"(
module top;
  int x = 0;
  initial begin
    while (1) begin
      x = x + 1;
    end
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  RunOptions opts;
  opts.max_loop_iters = 500;
  Kernel k(*design, opts);
  const auto res = k.Run();
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().code, ErrorCode::kWatchdogTimeout);
  EXPECT_EQ(static_cast<int>(res.error().CliExitCode()), 5);
  EXPECT_NE(res.error().message.find("500"), std::string::npos) << res.error().message;
}

TEST(RuntimeSafetyTest, InfiniteFunctionLoopWatchdog) {
  const auto design = frontend::CompileString("inf_func_loop.sv", R"(
module top;
  function automatic int spin();
    int acc = 0;
    while (1) begin
      acc = acc + 1;
    end
    return acc;
  endfunction

  int r;
  initial begin
    r = spin();
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  RunOptions opts;
  opts.max_loop_iters = 250;
  Kernel k(*design, opts);
  const auto res = k.Run();
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().code, ErrorCode::kWatchdogTimeout);
  EXPECT_EQ(static_cast<int>(res.error().CliExitCode()), 5);
}

TEST(RuntimeSafetyTest, ContinuousAssignFunctionTripsWatchdogAndRecursionCap) {
  // 1. Continuous assign calling a runaway loop function (no procedural processes).
  const auto spin_design = frontend::CompileString("cont_assign_spin.sv", R"(
module top;
  function automatic logic [7:0] spin(input logic [7:0] x);
    logic [7:0] acc = x;
    while (1) begin
      acc = acc + 8'd1;
    end
    return acc;
  endfunction

  logic [7:0] a = 8'd1;
  wire [7:0] y;
  assign y = spin(a);
endmodule
)");
  ASSERT_TRUE(spin_design.has_value()) << spin_design.error().Format();

  RunOptions spin_opts;
  spin_opts.max_loop_iters = 200;
  Kernel spin_k(*spin_design, spin_opts);
  const auto spin_res = spin_k.Run();
  ASSERT_FALSE(spin_res.has_value());
  EXPECT_EQ(spin_res.error().code, ErrorCode::kWatchdogTimeout);
  EXPECT_EQ(static_cast<int>(spin_res.error().CliExitCode()), 5);

  // 2. Continuous assign calling an infinitely recursive function.
  const auto rec_design = frontend::CompileString("cont_assign_rec.sv", R"(
module top;
  function automatic logic [7:0] boom(input logic [7:0] n);
    return boom(n + 8'd1);
  endfunction

  logic [7:0] a = 8'd0;
  wire [7:0] y;
  assign y = boom(a);
endmodule
)");
  ASSERT_TRUE(rec_design.has_value()) << rec_design.error().Format();

  RunOptions rec_opts;
  rec_opts.max_recursion_depth = 24;
  Kernel rec_k(*rec_design, rec_opts);
  const auto rec_res = rec_k.Run();
  ASSERT_FALSE(rec_res.has_value());
  EXPECT_EQ(rec_res.error().code, ErrorCode::kResourceLimit);
  EXPECT_EQ(static_cast<int>(rec_res.error().CliExitCode()), 5);
}

TEST(RuntimeSafetyTest, ZeroDelayCombOscillationWatchdog) {
  const auto design = frontend::CompileString("comb_osc.sv", R"(
module top;
  logic a = 1'b0;
  logic b = 1'b0;
  assign a = ~b;
  assign b = a;
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  RunOptions opts;
  opts.max_deltas_per_time = 200;
  Kernel k(*design, opts);
  const auto res = k.Run();
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().code, ErrorCode::kWatchdogTimeout);
  EXPECT_EQ(static_cast<int>(res.error().CliExitCode()), 5);
  EXPECT_NE(res.error().message.find("200"), std::string::npos) << res.error().message;
}

TEST(RuntimeSafetyTest, InfiniteFunctionAndTaskRecursionCap) {
  // 1. Infinite function recursion
  const auto fn_design = frontend::CompileString("inf_rec_fn.sv", R"(
module top;
  function automatic int boom(int n);
    return boom(n + 1);
  endfunction

  int v;
  initial begin
    v = boom(0);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(fn_design.has_value()) << fn_design.error().Format();

  RunOptions fn_opts;
  fn_opts.max_recursion_depth = 32;
  Kernel fn_k(*fn_design, fn_opts);
  const auto fn_res = fn_k.Run();
  ASSERT_FALSE(fn_res.has_value());
  EXPECT_EQ(fn_res.error().code, ErrorCode::kResourceLimit);
  EXPECT_EQ(static_cast<int>(fn_res.error().CliExitCode()), 5);
  EXPECT_NE(fn_res.error().message.find("32"), std::string::npos) << fn_res.error().message;

  // 2. Infinite task recursion
  const auto task_design = frontend::CompileString("inf_rec_task.sv", R"(
module top;
  task automatic dive(int n);
    dive(n + 1);
  endtask

  initial begin
    dive(0);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(task_design.has_value()) << task_design.error().Format();

  RunOptions task_opts;
  task_opts.max_recursion_depth = 24;
  Kernel task_k(*task_design, task_opts);
  const auto task_res = task_k.Run();
  ASSERT_FALSE(task_res.has_value());
  EXPECT_EQ(task_res.error().code, ErrorCode::kResourceLimit);
  EXPECT_EQ(static_cast<int>(task_res.error().CliExitCode()), 5);
  EXPECT_NE(task_res.error().message.find("24"), std::string::npos) << task_res.error().message;

  // 3. Valid bounded recursion succeeds cleanly within cap
  const auto ok_design = frontend::CompileString("fact.sv", R"(
module top;
  function automatic int fact(int n);
    if (n <= 1) return 1;
    return n * fact(n - 1);
  endfunction

  initial begin
    $display("FACT=%0d", fact(6));
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(ok_design.has_value()) << ok_design.error().Format();

  RunOptions ok_opts;
  ok_opts.max_recursion_depth = 32;
  Kernel ok_k(*ok_design, ok_opts);
  const auto ok_res = ok_k.Run();
  ASSERT_TRUE(ok_res.has_value()) << ok_res.error().Format();
  EXPECT_EQ(ok_res->stdout_text, "FACT=720\n");
}

TEST(RuntimeSafetyTest, HvlHeapMemoryCapAndBoundedReuse) {
  // 1. Unbounded class object allocation hits cap
  const auto obj_design = frontend::CompileString("heap_obj.sv", R"(
module top;
  class Node;
    int a;
    int b;
    int c;
    int d;
  endclass

  initial begin
    Node n;
    for (int i = 0; i < 10000; i = i + 1) begin
      n = new();
    end
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(obj_design.has_value()) << obj_design.error().Format();

  RunOptions obj_opts;
  obj_opts.max_mem_bytes_override = 4096;
  Kernel obj_k(*obj_design, obj_opts);
  const auto obj_res = obj_k.Run();
  ASSERT_FALSE(obj_res.has_value());
  EXPECT_EQ(obj_res.error().code, ErrorCode::kResourceLimit);
  EXPECT_EQ(static_cast<int>(obj_res.error().CliExitCode()), 5);

  // 2. Single oversized dynamic array allocation rejected before OOM
  const auto da_design = frontend::CompileString("heap_da.sv", R"(
module top;
  int arr[];
  initial begin
    arr = new[100000];
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(da_design.has_value()) << da_design.error().Format();

  RunOptions da_opts;
  da_opts.max_mem_bytes_override = 8192;
  Kernel da_k(*da_design, da_opts);
  const auto da_res = da_k.Run();
  ASSERT_FALSE(da_res.has_value());
  EXPECT_EQ(da_res.error().code, ErrorCode::kResourceLimit);
  EXPECT_EQ(static_cast<int>(da_res.error().CliExitCode()), 5);

  // 3. Steady-state push/pop queue stays under cap
  const auto q_design = frontend::CompileString("heap_q_ok.sv", R"(
module top;
  int q[$];
  initial begin
    for (int i = 0; i < 500; i = i + 1) begin
      q.push_back(i);
      q.pop_front();
    end
    $display("QSIZE=%0d", q.size());
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(q_design.has_value()) << q_design.error().Format();

  RunOptions q_opts;
  q_opts.max_mem_bytes_override = 4096;
  Kernel q_k(*q_design, q_opts);
  const auto q_res = q_k.Run();
  ASSERT_TRUE(q_res.has_value()) << q_res.error().Format();
  EXPECT_EQ(q_res->stdout_text, "QSIZE=0\n");
}

TEST(RuntimeSafetyTest, HvlSliceRespectsHeapMemoryCap) {
  // 1. Dynamic-array `__slice` reports ErrorCode::kResourceLimit when AllocDynArray hits cap.
  const auto da_slice_design = frontend::CompileString("heap_da_slice.sv", R"(
module top;
  int da[];
  int sl[];
  initial begin
    da = new[4];
    da[0] = 1;
    da[1] = 2;
    da[2] = 3;
    da[3] = 4;
    for (int i = 0; i < 1000; i = i + 1) begin
      sl = da[1:0];
    end
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(da_slice_design.has_value()) << da_slice_design.error().Format();

  RunOptions da_opts;
  da_opts.max_mem_bytes_override = 2048;
  Kernel da_k(*da_slice_design, da_opts);
  const auto da_res = da_k.Run();
  ASSERT_FALSE(da_res.has_value());
  EXPECT_EQ(da_res.error().code, ErrorCode::kResourceLimit);
  EXPECT_EQ(static_cast<int>(da_res.error().CliExitCode()), 5);

  // 2. Queue `__slice` reports ErrorCode::kResourceLimit when AllocQueue hits cap.
  const auto q_slice_design = frontend::CompileString("heap_q_slice.sv", R"(
module top;
  int q[$];
  int qs[$];
  initial begin
    q = '{1, 2, 3, 4};
    for (int i = 0; i < 1000; i = i + 1) begin
      qs = q[1:0];
    end
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(q_slice_design.has_value()) << q_slice_design.error().Format();

  RunOptions q_opts;
  q_opts.max_mem_bytes_override = 2048;
  Kernel q_k(*q_slice_design, q_opts);
  const auto q_res = q_k.Run();
  ASSERT_FALSE(q_res.has_value());
  EXPECT_EQ(q_res.error().code, ErrorCode::kResourceLimit);
  EXPECT_EQ(static_cast<int>(q_res.error().CliExitCode()), 5);
}

TEST(RuntimeSafetyTest, CooperativeRequestStopAndAtomicFlagThreadSafe) {
  const auto design = frontend::CompileString("coop_stop.sv", R"(
module top;
  logic clk = 0;
  logic [15:0] cnt = 0;
  always #1 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 16'd1;
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto tmp_vcd = std::filesystem::temp_directory_path() / "svpp_coop_stop_test.vcd";
  std::filesystem::remove(tmp_vcd);

  std::atomic<bool> stop_flag{false};
  RunOptions opts;
  opts.stop_flag = &stop_flag;
  opts.vcd_path = tmp_vcd;

  Kernel k(*design, opts);
  std::atomic<bool> started{false};
  Result<RunResult> run_res = RunResult{};
  std::thread sim_thread([&]() {
    started.store(true, std::memory_order_release);
    run_res = k.Run();
  });

  while (!started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  stop_flag.store(true, std::memory_order_release);
  sim_thread.join();

  ASSERT_TRUE(run_res.has_value()) << run_res.error().Format();
  EXPECT_TRUE(run_res->stopped_externally);
  EXPECT_FALSE(run_res->finished_by_system_task);

  const std::string vcd_text = ReadWholeFile(tmp_vcd);
  EXPECT_NE(vcd_text.find("$enddefinitions $end"), std::string::npos);
  EXPECT_NE(vcd_text.find("$dumpvars"), std::string::npos);
  std::filesystem::remove(tmp_vcd);

  // Also test Kernel::RequestStop() directly.
  Kernel k2(*design);
  std::atomic<bool> started2{false};
  Result<RunResult> run_res2 = RunResult{};
  std::thread sim_thread2([&]() {
    started2.store(true, std::memory_order_release);
    run_res2 = k2.Run();
  });
  while (!started2.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  k2.RequestStop();
  sim_thread2.join();

  ASSERT_TRUE(run_res2.has_value()) << run_res2.error().Format();
  EXPECT_TRUE(run_res2->stopped_externally);
}

TEST(RuntimeSafetyTest, CliFlagsAndSigintGracefulFlush) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_runtime_safety_cli";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  // 1. CLI --max-loop-iters exits with code 5
  const auto loop_sv = dir / "loop.sv";
  {
    std::ofstream f(loop_sv);
    f << "module top;\n"
      << "  int x = 0;\n"
      << "  initial while (1) x = x + 1;\n"
      << "endmodule\n";
  }
  const auto r_loop = RunSvppCli({"--max-loop-iters", "500", loop_sv.string()});
  EXPECT_TRUE(r_loop.exited_normally);
  EXPECT_EQ(r_loop.exit_code, 5) << r_loop.output;
  EXPECT_NE(r_loop.output.find("E_WATCHDOG_TIMEOUT"), std::string::npos) << r_loop.output;

  // 2. CLI --max-deltas-per-time exits with code 5
  const auto osc_sv = dir / "osc.sv";
  {
    std::ofstream f(osc_sv);
    f << "module top;\n"
      << "  logic a = 0, b = 0;\n"
      << "  assign a = ~b;\n"
      << "  assign b = a;\n"
      << "endmodule\n";
  }
  const auto r_osc = RunSvppCli({"--max-deltas-per-time=200", osc_sv.string()});
  EXPECT_TRUE(r_osc.exited_normally);
  EXPECT_EQ(r_osc.exit_code, 5) << r_osc.output;

  // 3. CLI --max-recursion-depth exits with code 5
  const auto rec_sv = dir / "rec.sv";
  {
    std::ofstream f(rec_sv);
    f << "module top;\n"
      << "  function automatic int f(int n); return f(n + 1); endfunction\n"
      << "  int x;\n"
      << "  initial begin x = f(0); $finish; end\n"
      << "endmodule\n";
  }
  const auto r_rec = RunSvppCli({"--max-recursion-depth", "20", rec_sv.string()});
  EXPECT_TRUE(r_rec.exited_normally);
  EXPECT_EQ(r_rec.exit_code, 5) << r_rec.output;
  EXPECT_NE(r_rec.output.find("E_RESOURCE_LIMIT"), std::string::npos) << r_rec.output;

  // 4. CLI --max-mem-mb exits with code 5 on oversized dynamic array
  const auto mem_sv = dir / "mem.sv";
  {
    std::ofstream f(mem_sv);
    f << "module top;\n"
      << "  int big[];\n"
      << "  initial begin big = new[500000]; $finish; end\n"
      << "endmodule\n";
  }
  const auto r_mem = RunSvppCli({"--max-mem-mb", "1", mem_sv.string()});
  EXPECT_TRUE(r_mem.exited_normally);
  EXPECT_EQ(r_mem.exit_code, 5) << r_mem.output;
  EXPECT_NE(r_mem.output.find("E_RESOURCE_LIMIT"), std::string::npos) << r_mem.output;

  // 5. Invalid CLI limit values (non-numeric or MiB-to-bytes overflow) rejected cleanly
  const auto r_bad = RunSvppCli({"--max-loop-iters", "not_a_number", loop_sv.string()});
  EXPECT_TRUE(r_bad.exited_normally);
  EXPECT_NE(r_bad.exit_code, 0);
  EXPECT_NE(r_bad.output.find("E_INVALID_OPTION"), std::string::npos) << r_bad.output;

  const auto r_ovf_mem = RunSvppCli({"--max-mem-mb", "17592186044416", mem_sv.string()});
  EXPECT_TRUE(r_ovf_mem.exited_normally);
  EXPECT_NE(r_ovf_mem.exit_code, 0);
  EXPECT_NE(r_ovf_mem.output.find("E_INVALID_OPTION"), std::string::npos) << r_ovf_mem.output;

  const auto r_ovf_wave = RunSvppCli({"--max-wave-mb", "17592186044416", mem_sv.string()});
  EXPECT_TRUE(r_ovf_wave.exited_normally);
  EXPECT_NE(r_ovf_wave.exit_code, 0);
  EXPECT_NE(r_ovf_wave.output.find("E_INVALID_OPTION"), std::string::npos) << r_ovf_wave.output;

  // 6. Live SIGINT graceful shutdown flushes VCD + $fopen (+ UCIS XML when FC4SC enabled) cleanly
  const auto sig_sv = dir / "sig_flush.sv";
  const auto vcd_out = dir / "sig_flush.vcd";
  const auto log_out = dir / "sig_fopen.txt";
  const auto ucis_out = dir / "sig_cov.xml";
  {
    std::ofstream f(sig_sv);
    f << "module top;\n"
      << "  logic clk = 0;\n"
      << "  logic [7:0] cnt = 0;\n"
      << "  int fd;\n";
#ifdef SVPP_HAS_FC4SC
    f << "  covergroup cg_sig;\n"
      << "    cp_cnt: coverpoint cnt { bins low = {[0:7]}; }\n"
      << "  endgroup\n"
      << "  cg_sig cg;\n";
#endif
    f << "  always #5 clk = ~clk;\n"
      << "  always_ff @(posedge clk) cnt <= cnt + 8'd1;\n"
      << "  initial begin\n"
      << "    fd = $fopen(\"" << log_out.string() << "\", \"w\");\n";
#ifdef SVPP_HAS_FC4SC
    f << "    cg = new();\n";
#endif
    f << "    #10;\n";
#ifdef SVPP_HAS_FC4SC
    f << "    cg.sample();\n";
#endif
    f << "    $fdisplay(fd, \"READY_FLUSH cnt=%0d\", cnt);\n"
      << "    forever #5;\n"
      << "  end\n"
      << "endmodule\n";
  }

  auto run_signal_case = [&](int signum, const std::filesystem::path& vcd_p,
                             const std::filesystem::path& log_p,
                             const std::filesystem::path& ucis_p) {
    std::filesystem::remove(vcd_p);
    std::filesystem::remove(log_p);
    std::filesystem::remove(ucis_p);

    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
      std::vector<std::string> storage = {
          SVPP_CLI_BIN_PATH,
          "--vcd",
          vcd_p.string(),
      };
#ifdef SVPP_HAS_FC4SC
      storage.emplace_back("--cov-out");
      storage.push_back(ucis_p.string());
#else
      (void)ucis_p;
#endif
      storage.push_back(sig_sv.string());
      std::vector<char*> argv;
      for (auto& s : storage) {
        argv.push_back(s.data());
      }
      argv.push_back(nullptr);
      ::execv(SVPP_CLI_BIN_PATH, argv.data());
      ::_exit(127);
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool ready = false;
    while (std::chrono::steady_clock::now() < deadline) {
      if (std::filesystem::exists(log_p) &&
          ReadWholeFile(log_p).find("READY_FLUSH") != std::string::npos) {
        ready = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(ready) << "child did not reach READY_FLUSH marker before timeout";

    ASSERT_EQ(::kill(child, signum), 0);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 128 + signum);

    const std::string flushed_log = ReadWholeFile(log_p);
    EXPECT_NE(flushed_log.find("READY_FLUSH"), std::string::npos);

    const std::string flushed_vcd = ReadWholeFile(vcd_p);
    EXPECT_NE(flushed_vcd.find("$enddefinitions $end"), std::string::npos);
    EXPECT_NE(flushed_vcd.find("$dumpvars"), std::string::npos);
    EXPECT_NE(flushed_vcd.find("#5\n"), std::string::npos);
#ifdef SVPP_HAS_FC4SC
    const std::string flushed_ucis = ReadWholeFile(ucis_p);
    EXPECT_NE(flushed_ucis.find("UCIS"), std::string::npos) << flushed_ucis;
#endif
  };

  run_signal_case(SIGINT, vcd_out, log_out, ucis_out);
  run_signal_case(SIGTERM, dir / "sigterm_flush.vcd", log_out, dir / "sigterm_cov.xml");

  std::filesystem::remove_all(dir);
}

}  // namespace
}  // namespace svpp::sim
