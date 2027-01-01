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
#include "svpp/sim/ir_cache_codegen.hpp"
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

TEST(RuntimeSafetyTest, TypeExprCastPreservesSignedness) {
  const auto design = frontend::CompileString("type_expr_cast_signed.sv", R"(
module top;
  logic signed [7:0] s_ref = -8'sd1;
  logic        [7:0] u_ref = 8'hFF;
  int s_ext;
  int u_ext;
  int s_lt;
  int u_lt;
  int s_add_lt;
  int m_add_lt;
  int dt_lt;

  initial begin
    s_ext    = type(s_ref)'(8'hFE);
    u_ext    = type(u_ref)'(8'hFE);
    s_lt     = (type(s_ref)'(8'hFF) < 0) ? 1 : 0;
    u_lt     = (type(u_ref)'(8'hFF) < 0) ? 1 : 0;
    s_add_lt = (type(s_ref + s_ref)'(8'h80) < 0) ? 1 : 0;
    m_add_lt = (type(s_ref + u_ref)'(8'h80) < 0) ? 1 : 0;
    dt_lt    = (type(logic signed [7:0])'(8'hFF) < 0) ? 1 : 0;
    $display("SEXT=%0d UEXT=%0d SLT=%0d ULT=%0d SADD=%0d MADD=%0d DT=%0d",
             s_ext, u_ext, s_lt, u_lt, s_add_lt, m_add_lt, dt_lt);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  const auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "SEXT=-2 UEXT=254 SLT=1 ULT=0 SADD=1 MADD=0 DT=1\n");
}

TEST(RuntimeSafetyTest, SvCallStackEmittedOnFatalAndRuntimeError) {
  // 1. `$fatal` inside nested task -> function emits SV call stack.
  const auto fatal_design = frontend::CompileString("stack_fatal.sv", R"(
module top;
  function automatic int inner_fn(int x);
    $fatal(1, "boom_inner");
    return x;
  endfunction

  task automatic outer_task();
    int r;
    r = inner_fn(7);
  endtask

  initial begin
    outer_task();
  end
endmodule
)");
  ASSERT_TRUE(fatal_design.has_value()) << fatal_design.error().Format();

  Kernel fk(*fatal_design);
  const auto fres = fk.Run();
  ASSERT_TRUE(fres.has_value()) << fres.error().Format();
  EXPECT_EQ(fres->fatal_count, 1u);
  const size_t hdr_pos = fres->stdout_text.find("SV call stack:");
  const size_t f0_pos = fres->stdout_text.find("#0 top.inner_fn");
  const size_t f1_pos = fres->stdout_text.find("#1 top.outer_task");
  EXPECT_NE(hdr_pos, std::string::npos) << fres->stdout_text;
  EXPECT_NE(f0_pos, std::string::npos) << fres->stdout_text;
  EXPECT_NE(f1_pos, std::string::npos) << fres->stdout_text;
  if (f0_pos != std::string::npos && f1_pos != std::string::npos) {
    EXPECT_LT(f0_pos, f1_pos) << fres->stdout_text;
  }

  // 2. `[E_RUNTIME]` (null class handle dereference) inside nested functions emits SV call stack.
  const auto rt_design = frontend::CompileString("stack_runtime_err.sv", R"(
module top;
  class Box;
    int val;
  endclass

  function automatic int leaf_fn(Box b);
    return b.val;
  endfunction

  function automatic int mid_fn(Box b);
    return leaf_fn(b);
  endfunction

  int out_v;
  initial begin
    automatic Box b = null;
    out_v = mid_fn(b);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(rt_design.has_value()) << rt_design.error().Format();

  Kernel rk(*rt_design);
  const auto rres = rk.Run();
  ASSERT_FALSE(rres.has_value());
  EXPECT_EQ(rres.error().code, ErrorCode::kRuntime);
  const std::string& msg = rres.error().message;
  const size_t rhdr = msg.find("SV call stack:");
  const size_t rf0 = msg.find("#0 top.leaf_fn");
  const size_t rf1 = msg.find("#1 top.mid_fn");
  EXPECT_NE(rhdr, std::string::npos) << msg;
  EXPECT_NE(rf0, std::string::npos) << msg;
  EXPECT_NE(rf1, std::string::npos) << msg;
  if (rf0 != std::string::npos && rf1 != std::string::npos) {
    EXPECT_LT(rf0, rf1) << msg;
  }
}

TEST(RuntimeSafetyTest, SystemTaskAndFuncReturnExitStatus) {
  const auto design = frontend::CompileString("system_rc.sv", R"(
module top;
  int rc0;
  int rc7;
  initial begin
    $system("exit 0");
    rc0 = $system("exit 0");
    rc7 = $system("exit 7");
    $display("RC0=%0d RC7=%0d", rc0, rc7);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  const auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "RC0=0 RC7=7\n");
}

TEST(RuntimeSafetyTest, SuspendedTaskFramesDoNotLeakIntoUnrelatedFatalStacktrace) {
  // 1. P0 suspends inside `suspended_task()` at #0 waiting `#10`, while an SVA `assert property`
  //    action block fires `$fatal` at `#5`: `suspended_task` must NOT leak into the stacktrace.
  const auto sva_design = frontend::CompileString("stack_no_leak_sva.sv", R"(
module top;
  logic clk = 0;
  logic bad = 0;

  task automatic suspended_task();
    #10;
  endtask

  initial begin
    suspended_task();
  end

  initial begin
    #4;
    bad = 1;
    #1;
    clk = 1;
    #20;
    $finish;
  end

  p_fail: assert property (@(posedge clk) !bad)
    else $fatal(1, "sva_fail_at_5");
endmodule
)");
  ASSERT_TRUE(sva_design.has_value()) << sva_design.error().Format();

  Kernel sk(*sva_design);
  const auto sres = sk.Run();
  ASSERT_TRUE(sres.has_value()) << sres.error().Format();
  EXPECT_EQ(sres->fatal_count, 1u);
  EXPECT_NE(sres->stdout_text.find("sva_fail_at_5"), std::string::npos) << sres->stdout_text;
  EXPECT_EQ(sres->stdout_text.find("suspended_task"), std::string::npos) << sres->stdout_text;

  // 2. P0 suspends inside `suspended_task()` waiting `#10`, while P1 calls `other_fn()` at `#5`
  //    which fires `$fatal`: stacktrace must show `other_fn` and NOT `suspended_task`.
  const auto proc_design = frontend::CompileString("stack_no_leak_proc.sv", R"(
module top;
  task automatic suspended_task();
    #10;
  endtask

  function automatic int other_fn();
    $fatal(1, "proc_fail_at_5");
    return 0;
  endfunction

  initial begin
    suspended_task();
  end

  initial begin
    int r;
    #5;
    r = other_fn();
  end
endmodule
)");
  ASSERT_TRUE(proc_design.has_value()) << proc_design.error().Format();

  Kernel pk(*proc_design);
  const auto pres = pk.Run();
  ASSERT_TRUE(pres.has_value()) << pres.error().Format();
  EXPECT_EQ(pres->fatal_count, 1u);
  EXPECT_NE(pres->stdout_text.find("proc_fail_at_5"), std::string::npos) << pres->stdout_text;
  EXPECT_NE(pres->stdout_text.find("top.other_fn"), std::string::npos) << pres->stdout_text;
  EXPECT_EQ(pres->stdout_text.find("suspended_task"), std::string::npos) << pres->stdout_text;
}

TEST(RuntimeSafetyTest, TypeExprCastHandlesClassFieldsStringsAndContainerIndexing) {
  const auto design = frontend::CompileString("type_expr_cast_hvl.sv", R"(
module top;
  typedef struct {
    string label;
    logic signed [7:0] tag;
  } item_s;

  class Packet;
    logic signed [7:0] s_fld;
    logic        [7:0] u_fld;
    string             str_fld;

    function automatic int check_in_class();
      int s_val;
      int u_val;
      string s_cast;
      s_val  = type(s_fld)'(8'hFE);
      u_val  = type(u_fld)'(8'hFE);
      s_cast = type(str_fld)'(8'h41);
      return (s_val == -2 && u_val == 254 && s_cast == "A") ? 1 : 0;
    endfunction
  endclass

  logic signed [7:0] q[$];
  logic        [7:0] uq[$];
  item_s st;
  int cls_ok;
  int obj_s;
  int obj_u;
  string obj_str;
  string st_str;
  int st_tag;
  int q_s;
  int uq_u;
  int stime_u;
  int oh_w;
  string cat_str;

  initial begin
    automatic Packet pkt = new();
    q.push_back(-8'sd1);
    uq.push_back(8'hFF);
    st.label = "hi";
    st.tag = -8'sd1;

    cls_ok  = pkt.check_in_class();
    obj_s   = type(pkt.s_fld)'(8'hFE);
    obj_u   = type(pkt.u_fld)'(8'hFE);
    obj_str = type(pkt.str_fld)'(8'h42);
    st_str  = type(st.label)'(8'h43);
    st_tag  = type(st.tag)'(8'hFE);
    q_s     = type(q[0])'(8'hFE);
    uq_u    = type(uq[0])'(8'hFE);
    stime_u = (type($stime)'(-1) > 0) ? 1 : 0;
    oh_w    = type($onehot(uq[0]))'(2'b10);
    cat_str = type({st.label, "!"})'(8'h44);

    $display("CLS=%0d OBJS=%0d OBJU=%0d OBJSTR=%s STSTR=%s STTAG=%0d QS=%0d UQU=%0d STIMEU=%0d OH=%0d CAT=%s",
             cls_ok, obj_s, obj_u, obj_str, st_str, st_tag, q_s, uq_u, stime_u, oh_w, cat_str);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  const auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "CLS=1 OBJS=-2 OBJU=254 OBJSTR=B STSTR=C STTAG=-2 QS=-2 UQU=254 STIMEU=1 OH=0 CAT=D\n");
}

TEST(RuntimeSafetyTest, InitRegModesZeroOneRandomAndPreservePresetAndNets) {
  const auto design = frontend::CompileString("initreg_modes.sv", R"(
module top;
  logic         r1;
  logic [31:0]  r32;
  logic [127:0] r128;
  logic [255:0] r256;
  logic [15:0]  mem2d [0:1][0:3];
  logic [7:0]   preset = 8'hA5;
  logic [7:0]   zero_preset = 8'h00;
  bit   [7:0]   two_state = 8'h3C;
  wire  [7:0]   float_net;
  wire  [7:0]   driven_net;
  assign driven_net = r32[7:0];

  initial begin
    #1;
    $display("UNK=%0d,%0d,%0d,%0d,%0d,%0d",
             $isunknown(r1), $isunknown(r32), $isunknown(r128), $isunknown(r256),
             $isunknown(mem2d[0][2]), $isunknown(mem2d[1][3]));
    $display("VALS=%b|%08x|%032x|%064x|%04x|%04x",
             r1, r32, r128, r256, mem2d[0][2], mem2d[1][3]);
    $display("KEEP=%02x|%02x|%02x|%b|%0d",
             preset, zero_preset, two_state, float_net, (driven_net === r32[7:0]));
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Mode 0: all uninitialized 4-state registers and 2D array elements become 0.
  {
    RunOptions opts;
    opts.initreg.mode = InitRegMode::kZero;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("UNK=0,0,0,0,0,0\n"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("VALS=0|00000000|00000000000000000000000000000000|"
                                    "0000000000000000000000000000000000000000000000000000000000000000|"
                                    "0000|0000\n"),
              std::string::npos)
        << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("KEEP=a5|00|3c|zzzzzzzz|1\n"), std::string::npos)
        << res->stdout_text;
  }

  // Mode 1: all uninitialized 4-state registers and 2D array elements become all 1s.
  {
    RunOptions opts;
    opts.initreg.mode = InitRegMode::kOne;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("UNK=0,0,0,0,0,0\n"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("VALS=1|ffffffff|ffffffffffffffffffffffffffffffff|"
                                    "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff|"
                                    "ffff|ffff\n"),
              std::string::npos)
        << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("KEEP=a5|00|3c|zzzzzzzz|1\n"), std::string::npos)
        << res->stdout_text;
  }

  // Mode random: zero X/Z bits, preset & wire preserved, scalar == parallel bit-identically.
  {
    RunOptions opts_s;
    opts_s.initreg.mode = InitRegMode::kRandom;
    opts_s.initreg.seed = 42u;
    opts_s.backend = BackendKind::kCpuScalar;
    Kernel ks(*design, opts_s);
    const auto rs = ks.Run();
    ASSERT_TRUE(rs.has_value()) << rs.error().Format();
    EXPECT_NE(rs->stdout_text.find("UNK=0,0,0,0,0,0\n"), std::string::npos) << rs->stdout_text;
    EXPECT_NE(rs->stdout_text.find("KEEP=a5|00|3c|zzzzzzzz|1\n"), std::string::npos)
        << rs->stdout_text;
    EXPECT_EQ(rs->stdout_text.find("VALS=0|00000000|00000000000000000000000000000000|"),
              std::string::npos);

    RunOptions opts_p = opts_s;
    opts_p.backend = BackendKind::kCpuParallel;
    opts_p.threads = 2;
    Kernel kp(*design, opts_p);
    const auto rp = kp.Run();
    ASSERT_TRUE(rp.has_value()) << rp.error().Format();
    EXPECT_EQ(rs->stdout_text, rp->stdout_text);
  }
}

TEST(RuntimeSafetyTest, InitRegPathHashedDeterminismAcrossHierarchyAndSeeds) {
  const auto design_a = frontend::CompileString("initreg_det_a.sv", R"(
module top;
  logic [31:0]  target_reg;
  logic [127:0] target_wide;
  logic [15:0]  target_arr [0:1][0:2];

  initial begin
    $display("%08x|%032x|%04x|%04x|%04x",
             target_reg, target_wide, target_arr[0][0], target_arr[0][2], target_arr[1][1]);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design_a.has_value()) << design_a.error().Format();

  // Insert unrelated registers BEFORE `target_reg`, shifting all signal indices.
  const auto design_b = frontend::CompileString("initreg_det_b.sv", R"(
module top;
  logic [31:0]  dummy_added;
  logic [127:0] dummy_wide;
  logic [7:0]   dummy_arr [0:3];
  logic [31:0]  target_reg;
  logic [127:0] target_wide;
  logic [15:0]  target_arr [0:1][0:2];

  initial begin
    $display("%08x|%032x|%04x|%04x|%04x",
             target_reg, target_wide, target_arr[0][0], target_arr[0][2], target_arr[1][1]);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design_b.has_value()) << design_b.error().Format();

  RunOptions opts_42;
  opts_42.initreg.mode = InitRegMode::kRandom;
  opts_42.initreg.seed = 42u;

  Kernel ka(*design_a, opts_42);
  const auto ra = ka.Run();
  ASSERT_TRUE(ra.has_value()) << ra.error().Format();

  Kernel kb(*design_b, opts_42);
  const auto rb = kb.Run();
  ASSERT_TRUE(rb.has_value()) << rb.error().Format();
  EXPECT_EQ(ra->stdout_text, rb->stdout_text)
      << "Path-hashed initreg must be invariant to unrelated signals added earlier in the module";

  RunOptions opts_43 = opts_42;
  opts_43.initreg.seed = 43u;
  Kernel ka2(*design_a, opts_43);
  const auto ra2 = ka2.Run();
  ASSERT_TRUE(ra2.has_value()) << ra2.error().Format();
  EXPECT_NE(ra->stdout_text, ra2->stdout_text)
      << "Changing --initreg-seed must change deterministic random values";
}

TEST(RuntimeSafetyTest, InitRegScopeConfigFilteringAndFailClosed) {
  const auto design = frontend::CompileString("initreg_scope.sv", R"(
module sub_blk;
  logic [31:0] s_reg;
endmodule

module dut_blk;
  logic [31:0] d_reg;
  sub_blk u_sub();
  sub_blk u_zero();
endmodule

module tb_probe;
  logic [15:0] p_reg;
endmodule

module tb_mon;
  logic [15:0] tb_reg;
  sub_blk u_mon_child();
endmodule

module top;
  dut_blk  u_dut();
  tb_probe u_probe();
  tb_mon   u_tb();

  initial begin
    $display("DUT_UNK=%0d SUB=%08x ZERO=%08x PROBE_UNK=%0d TB_UNK=%0d TB_CHILD_UNK=%0d",
             $isunknown(u_dut.d_reg), u_dut.u_sub.s_reg, u_dut.u_zero.s_reg,
             $isunknown(u_probe.p_reg), $isunknown(u_tb.tb_reg),
             $isunknown(u_tb.u_mon_child.s_reg));
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto tmp_dir =
      std::filesystem::temp_directory_path() / ("svpp_initreg_cfg_" + std::to_string(::getpid()));
  std::filesystem::create_directories(tmp_dir);
  const auto good_cfg = tmp_dir / "initreg.cfg";
  {
    std::ofstream out(good_cfg);
    out << "# Scope filtering config\n"
        << "default random\n"
        << "// Exclude probe module and TB subtree\n"
        << "module tb_probe noinit\n"
        << "tree top.u_tb noinit\n"
        << "instance top.u_dut.u_sub 1\n"
        << "instance top.u_dut.u_zero 0\n";
  }

  // 1. Direct config file via RunOptions::initreg.
  RunOptions opts;
  opts.initreg.seed = 77u;
  opts.initreg.config_path = good_cfg;
  Kernel k1(*design, opts);
  const auto r1 = k1.Run();
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  EXPECT_EQ(r1->stdout_text,
            "DUT_UNK=0 SUB=ffffffff ZERO=00000000 PROBE_UNK=1 TB_UNK=1 TB_CHILD_UNK=1\n");

  // 2. Same config via +initreg+* plusargs produces bit-identical result.
  RunOptions pa_opts;
  pa_opts.plusargs = {"initreg+seed+77", "initreg+config+" + good_cfg.string()};
  Kernel k2(*design, pa_opts);
  const auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(r2->stdout_text, r1->stdout_text);

  // 3. Instance glob exclusion (`instance top.u_tb.* noinit`).
  const auto glob_cfg = tmp_dir / "glob.cfg";
  {
    std::ofstream out(glob_cfg);
    out << "default 1\n"
        << "instance top.u_tb.* noinit\n"
        << "instance top.u_probe.* noinit\n"
        << "instance top.u_dut.u_zero 0\n";
  }
  RunOptions g_opts;
  g_opts.initreg.config_path = glob_cfg;
  Kernel k3(*design, g_opts);
  const auto r3 = k3.Run();
  ASSERT_TRUE(r3.has_value()) << r3.error().Format();
  EXPECT_EQ(r3->stdout_text,
            "DUT_UNK=0 SUB=ffffffff ZERO=00000000 PROBE_UNK=1 TB_UNK=1 TB_CHILD_UNK=1\n");

  // 4. Missing config file fails closed with ErrorCode::kIo.
  RunOptions miss_opts;
  miss_opts.initreg.config_path = tmp_dir / "does_not_exist.cfg";
  Kernel km(*design, miss_opts);
  const auto rm = km.Run();
  ASSERT_FALSE(rm.has_value());
  EXPECT_EQ(rm.error().code, ErrorCode::kIo);

  // 5. Malformed config file fails closed with ErrorCode::kInvalidOption.
  const auto bad_cfg = tmp_dir / "malformed.cfg";
  {
    std::ofstream out(bad_cfg);
    out << "bogus_directive top.u_dut 1\n";
  }
  RunOptions bad_opts;
  bad_opts.initreg.config_path = bad_cfg;
  Kernel kb(*design, bad_opts);
  const auto rb = kb.Run();
  ASSERT_FALSE(rb.has_value());
  EXPECT_EQ(rb.error().code, ErrorCode::kInvalidOption);

  // 6. Malformed +initreg+ plusarg fails closed with ErrorCode::kInvalidOption.
  RunOptions bad_pa;
  bad_pa.plusargs = {"initreg+bogus"};
  Kernel kbp(*design, bad_pa);
  const auto rbp = kbp.Run();
  ASSERT_FALSE(rbp.has_value());
  EXPECT_EQ(rbp.error().code, ErrorCode::kInvalidOption);

  std::filesystem::remove_all(tmp_dir);
}

TEST(RuntimeSafetyTest, InitRegPreservesExplicitStaticInitializersWithXBits) {
  const auto design = frontend::CompileString("initreg_explicit_x.sv", R"(
package init_pkg;
  logic [7:0] pkg_x = 8'hAx;
  logic [7:0] pkg_u;
endpackage

module top;
  import init_pkg::*;
  typedef struct packed {
    logic [3:0] hi;
    bit   [3:0] lo;
  } mix_s;

  logic [7:0] x = 8'hAx;
  logic [7:0] y = 8'hxx;
  logic [7:0] z;
  mix_s       st;

  initial begin
    #1;
    $display("X=%b Y=%b Z_UNK=%0d ST_HI_UNK=%0d ST_LO=%b PKGX=%b PKGU_UNK=%0d",
             x, y, $isunknown(z), $isunknown(st.hi), st.lo, pkg_x, $isunknown(pkg_u));
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto check_design = [&](const ir::SimDesign& d) {
    for (InitRegMode mode : {InitRegMode::kZero, InitRegMode::kOne, InitRegMode::kRandom}) {
      RunOptions opts;
      opts.initreg.mode = mode;
      opts.initreg.seed = 123u;
      Kernel k(d, opts);
      const auto res = k.Run();
      ASSERT_TRUE(res.has_value()) << res.error().Format();
      EXPECT_EQ(res->stdout_text,
                "X=1010xxxx Y=xxxxxxxx Z_UNK=0 ST_HI_UNK=0 ST_LO=0000 PKGX=1010xxxx PKGU_UNK=0\n")
          << "mode=" << static_cast<int>(mode);
    }
  };

  check_design(*design);

  // Verify `SimSignal::has_explicit_init` survives `.ircache` save/load round-trip.
  const auto cache_path = std::filesystem::temp_directory_path() / "svpp_initreg_expl_x.ircache";
  std::filesystem::remove(cache_path);
  ASSERT_TRUE(SaveSimDesignCache(*design, cache_path, "initreg_expl_x_fp").has_value());
  auto loaded = LoadSimDesignCache(cache_path, "initreg_expl_x_fp");
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  check_design(*loaded);
  std::filesystem::remove(cache_path);
}

TEST(RuntimeSafetyTest, InitRegInstanceVsTreeAndGlobbedTreeDescendants) {
  const auto design = frontend::CompileString("initreg_inst_vs_tree.sv", R"(
module leaf_blk;
  logic [7:0] l_reg;
endmodule

module dut_blk;
  logic [7:0] d_reg;
  leaf_blk u_child();
endmodule

module lane_blk;
  logic [7:0] ln_reg;
  leaf_blk u_sub();
endmodule

module top;
  dut_blk  u_dut();
  dut_blk  u_dut2();
  lane_blk u_lane0();

  initial begin
    #1;
    $display("DUT=%02x DUT_CHILD_UNK=%0d DUT2_UNK=%0d DUT2_CHILD_UNK=%0d LANE0=%02x LANE0_SUB=%02x",
             u_dut.d_reg, $isunknown(u_dut.u_child.l_reg), $isunknown(u_dut2.d_reg),
             $isunknown(u_dut2.u_child.l_reg), u_lane0.ln_reg, u_lane0.u_sub.l_reg);
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto tmp_dir =
      std::filesystem::temp_directory_path() / ("svpp_initreg_tree_" + std::to_string(::getpid()));
  std::filesystem::create_directories(tmp_dir);

  // 1. `instance top.u_dut 1` initializes `top.u_dut` WITHOUT overriding child `top.u_dut.u_child`,
  //    and `tree top.u_lane? 0` matches both `top.u_lane0` and descendant `top.u_lane0.u_sub`.
  const auto cfg1 = tmp_dir / "inst_vs_tree.cfg";
  {
    std::ofstream out(cfg1);
    out << "default noinit\n"
        << "instance top.u_dut 1\n"
        << "tree top.u_lane? 0\n";
  }
  {
    RunOptions opts;
    opts.initreg.config_path = cfg1;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text,
              "DUT=ff DUT_CHILD_UNK=1 DUT2_UNK=1 DUT2_CHILD_UNK=1 LANE0=00 LANE0_SUB=00\n");
  }

  // 2. `tree top.u_dut 1` matches `top.u_dut` and `top.u_dut.u_child`, but NEVER `top.u_dut2`.
  const auto cfg2 = tmp_dir / "tree_boundary.cfg";
  {
    std::ofstream out(cfg2);
    out << "default noinit\n"
        << "tree top.u_dut 1\n"
        << "tree top.u_lane? 0\n";
  }
  {
    RunOptions opts;
    opts.initreg.config_path = cfg2;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text,
              "DUT=ff DUT_CHILD_UNK=0 DUT2_UNK=1 DUT2_CHILD_UNK=1 LANE0=00 LANE0_SUB=00\n");
  }

  std::filesystem::remove_all(tmp_dir);
}

TEST(RuntimeSafetyTest, InitRegTreeDepthAndCompatPlusargSemantics) {
  const auto design = frontend::CompileString("initreg_tree_depth.sv", R"sv(
module leaf_blk;
  logic [7:0] lf_reg;
endmodule

module child_blk;
  logic [7:0] ch_reg;
  leaf_blk u_leaf();
endmodule

module sub_blk;
  logic [7:0] sub_reg;
  child_blk u_child();
endmodule

module other_blk;
  logic [7:0] oth_reg;
endmodule

module top;
  sub_blk   u_sub();
  other_blk u_other();

  initial begin
    #1;
    $display("SUB=%02x(%0d) CH=%02x(%0d) LF=%02x(%0d) OTH=%02x(%0d)",
             u_sub.sub_reg, $isunknown(u_sub.sub_reg),
             u_sub.u_child.ch_reg, $isunknown(u_sub.u_child.ch_reg),
             u_sub.u_child.u_leaf.lf_reg, $isunknown(u_sub.u_child.u_leaf.lf_reg),
             u_other.oth_reg, $isunknown(u_other.oth_reg));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto tmp_dir =
      std::filesystem::temp_directory_path() / ("svpp_initreg_depth_" + std::to_string(::getpid()));
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);

  // 1. `tree top.u_sub 0 0` -> unlimited depth under `top.u_sub`; `top.u_other` remains X.
  const auto cfg_d0 = tmp_dir / "d0.cfg";
  {
    std::ofstream out(cfg_d0);
    out << "tree top.u_sub 0 0\n";
  }
  {
    RunOptions opts;
    opts.initreg.config_path = cfg_d0;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text, "SUB=00(0) CH=00(0) LF=00(0) OTH=xx(1)\n");
  }

  // 2. `tree top.u_sub 1 0` -> ONLY `top.u_sub` itself, NOT `top.u_sub.u_child` or `u_leaf`.
  const auto cfg_d1 = tmp_dir / "d1.cfg";
  {
    std::ofstream out(cfg_d1);
    out << "tree top.u_sub 1 0\n";
  }
  {
    RunOptions opts;
    opts.initreg.config_path = cfg_d1;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text, "SUB=00(0) CH=xx(1) LF=xx(1) OTH=xx(1)\n");
  }

  // 3. `tree top.u_sub 2 1` -> `top.u_sub` and `top.u_sub.u_child`, NOT `u_leaf`.
  const auto cfg_d2 = tmp_dir / "d2.cfg";
  {
    std::ofstream out(cfg_d2);
    out << "tree top.u_sub 2 1\n";
  }
  {
    RunOptions opts;
    opts.initreg.config_path = cfg_d2;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text, "SUB=ff(0) CH=ff(0) LF=xx(1) OTH=xx(1)\n");
  }

  // 4. Invalid negative, non-numeric, or malformed tree path fails closed with kInvalidOption.
  EXPECT_FALSE(ParseInitRegConfigString("tree top.u_sub -1 0\n", "neg.cfg").has_value());
  EXPECT_FALSE(ParseInitRegConfigString("tree top.u_sub abc 0\n", "alpha.cfg").has_value());
  EXPECT_FALSE(ParseInitRegConfigString("tree top.u_sub. 1 0\n", "trail.cfg").has_value());
  EXPECT_FALSE(ParseInitRegConfigString("tree .top.u_sub 1 0\n", "lead.cfg").has_value());
  EXPECT_FALSE(ParseInitRegConfigString("tree top..u_sub 1 0\n", "dbl.cfg").has_value());

  // 4b. Wildcard depth enforcement: `*` must NOT cross `.` when `max_depth > 0`.
  const auto cfg_wild_d1 = tmp_dir / "wild_d1.cfg";
  {
    std::ofstream out(cfg_wild_d1);
    out << "tree top.* 1 0\n";
  }
  {
    RunOptions opts;
    opts.initreg.config_path = cfg_wild_d1;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    // Matches `top.u_sub` and `top.u_other` ONLY (NOT `top.u_sub.u_child` or `u_leaf`).
    EXPECT_EQ(res->stdout_text, "SUB=00(0) CH=xx(1) LF=xx(1) OTH=00(0)\n");
  }

  const auto cfg_wild_d2 = tmp_dir / "wild_d2.cfg";
  {
    std::ofstream out(cfg_wild_d2);
    out << "tree top.u_sub* 2 1\n";
  }
  {
    RunOptions opts;
    opts.initreg.config_path = cfg_wild_d2;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    // Matches `top.u_sub` and `top.u_sub.u_child` ONLY (NOT `u_leaf` or `u_other`).
    EXPECT_EQ(res->stdout_text, "SUB=ff(0) CH=ff(0) LF=xx(1) OTH=xx(1)\n");
  }

  // 5. `+vcs+initreg+*` directly in `RunOptions::plusargs` (ResolveInitRegPlan):
  //    (a) seed + config in BOTH orders initializes mentioned scope with seed 42 and keeps
  //        unmentioned `u_other` as X (`kNone`).
  const auto cfg_rand = tmp_dir / "sub_rand.cfg";
  {
    std::ofstream out(cfg_rand);
    out << "tree top.u_sub 2 random\n";
  }
  std::string out_seed_first;
  {
    RunOptions opts;
    opts.plusargs = {"vcs+initreg+42", "vcs+initreg+config+" + cfg_rand.string()};
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    out_seed_first = res->stdout_text;
    EXPECT_NE(out_seed_first.find("(0) CH="), std::string::npos) << out_seed_first;
    EXPECT_NE(out_seed_first.find("(0) LF=xx(1) OTH=xx(1)\n"), std::string::npos)
        << out_seed_first;
  }
  {
    RunOptions opts;
    opts.plusargs = {"+vcs+initreg+config+" + cfg_rand.string(), "+vcs+initreg+42"};
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text, out_seed_first);
  }

  //    (b) `+vcs+initreg+42` alone (no config) implies `kRandom` with seed 42 for all scopes.
  {
    RunOptions opts;
    opts.plusargs = {"vcs+initreg+42"};
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text.find("(1)"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("OTH="), std::string::npos) << res->stdout_text;

    RunOptions ref_opts;
    ref_opts.initreg.mode = InitRegMode::kRandom;
    ref_opts.initreg.seed = 42u;
    Kernel k_ref(*design, ref_opts);
    const auto ref_res = k_ref.Run();
    ASSERT_TRUE(ref_res.has_value()) << ref_res.error().Format();
    EXPECT_EQ(res->stdout_text, ref_res->stdout_text);
  }

  std::filesystem::remove_all(tmp_dir);
}

TEST(RuntimeSafetyTest, InitRegXAliasAndModtreeWithOptionalDepth) {
  const auto design = frontend::CompileString("initreg_x_modtree.sv", R"sv(
module leaf_unit;
  logic [7:0] lf_reg;
endmodule

module mid_unit;
  logic [7:0] mid_reg;
  leaf_unit u_leaf();
endmodule

module sub_unit;
  logic [7:0] sub_reg;
  mid_unit u_mid();
endmodule

module side_unit;
  logic [7:0] side_reg;
  leaf_unit u_side_leaf();
endmodule

module top;
  sub_unit  u_sub0();
  sub_unit  u_sub1();
  side_unit u_side();

  initial begin
    #1;
    $display("S0=%02x(%0d) M0=%02x(%0d) L0=%02x(%0d) S1=%02x(%0d) M1=%02x(%0d) L1=%02x(%0d) SD=%02x(%0d) SL=%02x(%0d)",
             u_sub0.sub_reg, $isunknown(u_sub0.sub_reg),
             u_sub0.u_mid.mid_reg, $isunknown(u_sub0.u_mid.mid_reg),
             u_sub0.u_mid.u_leaf.lf_reg, $isunknown(u_sub0.u_mid.u_leaf.lf_reg),
             u_sub1.sub_reg, $isunknown(u_sub1.sub_reg),
             u_sub1.u_mid.mid_reg, $isunknown(u_sub1.u_mid.mid_reg),
             u_sub1.u_mid.u_leaf.lf_reg, $isunknown(u_sub1.u_mid.u_leaf.lf_reg),
             u_side.side_reg, $isunknown(u_side.side_reg),
             u_side.u_side_leaf.lf_reg, $isunknown(u_side.u_side_leaf.lf_reg));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto tmp_dir =
      std::filesystem::temp_directory_path() / ("svpp_initreg_modtree_" + std::to_string(::getpid()));
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);

  // 1. `modtree sub_unit 0` initializes every instance of `sub_unit` and all descendants to 0,
  //    while `u_side` (a different module tree) stays X.
  const auto cfg_mt0 = tmp_dir / "mt0.cfg";
  {
    std::ofstream out(cfg_mt0);
    out << "modtree sub_unit 0\n";
  }
  {
    RunOptions opts;
    opts.initreg.config_path = cfg_mt0;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(
        res->stdout_text,
        "S0=00(0) M0=00(0) L0=00(0) S1=00(0) M1=00(0) L1=00(0) SD=xx(1) SL=xx(1)\n");
  }

  // 2. `modtree sub_unit 1 1` -> ONLY `sub_unit` instances themselves (depth 1), NOT children.
  const auto cfg_mt1 = tmp_dir / "mt1.cfg";
  {
    std::ofstream out(cfg_mt1);
    out << "modtree sub_unit 1 1\n";
  }
  {
    RunOptions opts;
    opts.initreg.config_path = cfg_mt1;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(
        res->stdout_text,
        "S0=ff(0) M0=xx(1) L0=xx(1) S1=ff(0) M1=xx(1) L1=xx(1) SD=xx(1) SL=xx(1)\n");
  }

  // 3. `modtree sub_unit 2 0` -> `sub_unit` + direct child `mid_unit`, NOT grandchild `leaf_unit`.
  const auto cfg_mt2 = tmp_dir / "mt2.cfg";
  {
    std::ofstream out(cfg_mt2);
    out << "modtree sub_unit 2 0\n";
  }
  {
    RunOptions opts;
    opts.initreg.config_path = cfg_mt2;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(
        res->stdout_text,
        "S0=00(0) M0=00(0) L0=xx(1) S1=00(0) M1=00(0) L1=xx(1) SD=xx(1) SL=xx(1)\n");
  }

  // 4. Scoped `"x"` / `"X"` override under a broader `random` / `1` rule restores IEEE X init.
  const auto cfg_x = tmp_dir / "x_override.cfg";
  {
    std::ofstream out(cfg_x);
    out << "default 1\n"
        << "modtree sub_unit x\n"
        << "instance top.u_sub0 0\n"
        << "module side_unit X\n";
  }
  {
    RunOptions opts;
    opts.initreg.config_path = cfg_x;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(
        res->stdout_text,
        "S0=00(0) M0=xx(1) L0=xx(1) S1=xx(1) M1=xx(1) L1=xx(1) SD=xx(1) SL=ff(0)\n");
  }

  // 5. Scoped `"x"` override under `default random` restores X on targeted subtree while others
  //    remain deterministic non-X random values.
  const auto cfg_rand_x = tmp_dir / "rand_x.cfg";
  {
    std::ofstream out(cfg_rand_x);
    out << "default random\n"
        << "modtree mid_unit X\n";
  }
  {
    RunOptions opts;
    opts.initreg.seed = 99u;
    opts.initreg.config_path = cfg_rand_x;
    Kernel k(*design, opts);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("M0=xx(1) L0=xx(1)"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("M1=xx(1) L1=xx(1)"), std::string::npos) << res->stdout_text;
    EXPECT_EQ(res->stdout_text.find("S0=xx(1)"), std::string::npos) << res->stdout_text;
    EXPECT_EQ(res->stdout_text.find("SD=xx(1)"), std::string::npos) << res->stdout_text;
    EXPECT_EQ(res->stdout_text.find("SL=xx(1)"), std::string::npos) << res->stdout_text;
  }

  // 6. Malformed `modtree` directives fail closed with kInvalidOption.
  EXPECT_FALSE(ParseInitRegConfigString("modtree sub_unit -1 0\n", "mt_neg.cfg").has_value());
  EXPECT_FALSE(ParseInitRegConfigString("modtree sub_unit bad 0\n", "mt_bad.cfg").has_value());
  EXPECT_FALSE(ParseInitRegConfigString("modtree sub_unit\n", "mt_short.cfg").has_value());

  std::filesystem::remove_all(tmp_dir);
}

}  // namespace
}  // namespace svpp::sim
