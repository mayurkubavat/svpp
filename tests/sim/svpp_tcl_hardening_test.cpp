/// @file svpp_tcl_hardening_test.cpp
/// @brief Adversarial security, lifetime, edge-case, and CLI hardening tests for
///        `svpp::control::SimController`, `svpp::control::WaveDumpManager`,
///        `svpp::tcl::TclEngine`, MCP `sim_script`, and `sv++` CLI Tcl flags.

#include <gtest/gtest.h>

#ifdef _WIN32
#include <process.h>
#define SVPP_HARDEN_POPEN _popen
#define SVPP_HARDEN_PCLOSE _pclose
#else
#include <sys/wait.h>
#include <unistd.h>
#define SVPP_HARDEN_POPEN popen
#define SVPP_HARDEN_PCLOSE pclose
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/control/sim_controller.hpp"
#include "svpp/frontend/ip_protect.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/mcp/server.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"
#if defined(SVPP_HAS_TCL)
#include "svpp/tcl/tcl_engine.hpp"
#endif

namespace {

constexpr std::string_view kMemCounterDut = R"sv(
`timescale 1ns/1ps
module tb;
  logic clk = 1'b0;
  logic [7:0] cnt = 8'h00;
  logic [7:0] sig = 8'h01;
  logic [7:0] mem [0:3];

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    cnt <= cnt + 8'd1;
    mem[cnt[1:0]] <= cnt;
  end

  initial begin
    #200;
    $finish;
  end
endmodule
)sv";

#if defined(SVPP_HAS_TCL)
std::filesystem::path MakeUniqueTempDir(std::string_view tag) {
  static std::atomic<uint64_t> seq{0};
#ifdef _WIN32
  const uint64_t pid = static_cast<uint64_t>(::_getpid());
#else
  const uint64_t pid = static_cast<uint64_t>(::getpid());
#endif
  std::error_code ec;
  const auto base = std::filesystem::temp_directory_path(ec);
  const auto dir = base / ("svpp_tcl_harden_" + std::string(tag) + "_" + std::to_string(pid) + "_" +
                           std::to_string(seq.fetch_add(1u)));
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  return dir;
}

std::string ReadWholeText(const std::filesystem::path& p) {
  std::ifstream ifs(p, std::ios::binary);
  std::ostringstream ss;
  ss << ifs.rdbuf();
  return ss.str();
}

std::string RunCliCmd(const std::string& cmd, int& exit_code) {
  std::string out;
#ifdef _WIN32
  const std::string shell_cmd = "\"" + cmd + "\"";
  FILE* pipe = SVPP_HARDEN_POPEN(shell_cmd.c_str(), "r");
#else
  FILE* pipe = SVPP_HARDEN_POPEN(cmd.c_str(), "r");
#endif
  if (pipe == nullptr) {
    exit_code = -1;
    return out;
  }
  std::array<char, 512> buf{};
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
    out.append(buf.data());
  }
  const int st = SVPP_HARDEN_PCLOSE(pipe);
#ifdef _WIN32
  exit_code = st;
#else
  exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : st;
#endif
  return out;
}
#endif

svpp::ir::SimDesign CompileSv(std::string_view name, std::string_view src) {
  auto res = svpp::frontend::CompileString(std::string(name), std::string(src));
  if (!res.has_value()) {
    ADD_FAILURE() << res.error().Format();
    return svpp::ir::SimDesign{};
  }
  return std::move(*res);
}

// 1. IEEE 1735 IP protection across SimController, TclEngine, and ExecLineScript (MCP path).
TEST(SvppTclHardeningTest, Ieee1735IpProtectionBlocksDiscoveryReadForceAndDrivers) {
  constexpr std::string_view kSecretIp = R"sv(
module secret_mixer(input logic [7:0] din, output logic [7:0] out_val);
  logic [7:0] vault_secret_key = 8'h5A;
  logic [7:0] hidden_stage_reg;
  always_comb begin
    hidden_stage_reg = din ^ vault_secret_key;
    out_val = hidden_stage_reg + 8'h03;
  end
endmodule
)sv";

  svpp::frontend::IpEncryptOptions enc;
  enc.key_owner = "acme_silicon";
  enc.key_name = "harden_k1";
  enc.data_method = "aes128-cbc";
  enc.key_bytes = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  enc.rights.allow_waveform = false;
  enc.rights.allow_vpi = false;
  enc.rights.allow_debug = false;
  enc.rights.error_handling = svpp::ir::IpErrorHandling::kRedact;
  enc.rights.viewport_signals = {"out_val"};

  auto env = svpp::frontend::EncryptEnvelope1735(kSecretIp, enc);
  ASSERT_TRUE(env.has_value()) << env.error().Format();

  const std::string full_sv = *env + R"sv(
`timescale 1ns/1ps
module top;
  logic [7:0] x = 8'h10;
  wire [7:0] y;
  secret_mixer u_ip(.din(x), .out_val(y));
  initial begin
    #10;
    $finish;
  end
endmodule
)sv";

  svpp::frontend::IpKeyStore ks;
  ks.AddKey("acme_silicon", "harden_k1", enc.key_bytes);
  svpp::frontend::CompileOptions copts;
  copts.ip_key_resolver = ks.AsResolver();

  auto cres = svpp::frontend::CompileStringWithDiagnostics("ip_harden.sv", full_sv, copts);
  ASSERT_TRUE(cres.Ok()) << cres.diagnostics.FirstError().Format();

  svpp::sim::Kernel kernel(*cres.design);
  svpp::control::WaveDumpManager dumps(*cres.design);
  dumps.Attach(kernel);
  svpp::control::SimController ctrl(*cres.design, kernel, dumps);

  ASSERT_TRUE(ctrl.RunWithActions(5000u, false).has_value());

  const auto sigs = ctrl.FindSignals("*");
  for (const auto& s : sigs) {
    EXPECT_EQ(s.find("vault_secret_key"), std::string::npos) << s;
    EXPECT_EQ(s.find("hidden_stage_reg"), std::string::npos) << s;
  }
  EXPECT_NE(std::find(sigs.begin(), sigs.end(), "top.x"), sigs.end());
  EXPECT_NE(std::find(sigs.begin(), sigs.end(), "top.y"), sigs.end());

  const auto scopes = ctrl.FindScopes("*");
  EXPECT_NE(std::find(scopes.begin(), scopes.end(), "top"), scopes.end());
  EXPECT_EQ(std::find(scopes.begin(), scopes.end(), "top.u_ip"), scopes.end());

  EXPECT_FALSE(ctrl.GetSignal("top.u_ip.vault_secret_key").has_value());
  EXPECT_FALSE(ctrl.DescribeObject("top.u_ip.vault_secret_key").has_value());
  EXPECT_FALSE(ctrl.ApplyForce("top.u_ip.vault_secret_key", "8'h00").has_value());
  EXPECT_TRUE(ctrl.Release("*").has_value());

  // Line-script engine (shared with MCP `sim_script`) must obey the same IP boundary.
  std::ostringstream script_out;
  EXPECT_TRUE(ctrl.ExecLineScript("signals *", script_out).has_value());
  EXPECT_EQ(script_out.str().find("vault_secret_key"), std::string::npos);
  EXPECT_FALSE(ctrl.ExecLineScript("get top.u_ip.vault_secret_key", script_out).has_value());
  EXPECT_FALSE(
      ctrl.ExecLineScript("force top.u_ip.vault_secret_key 8'h00", script_out).has_value());

#if defined(SVPP_HAS_TCL)
  std::ostringstream tcl_out;
  svpp::tcl::TclOptions topts;
  topts.out = &tcl_out;
  auto eng = svpp::tcl::TclEngine::Create(ctrl, topts);
  ASSERT_TRUE(eng.has_value()) << eng.error().Format();
  EXPECT_FALSE((*eng)->EvalString("drivers top.u_ip.vault_secret_key").has_value());
  EXPECT_FALSE((*eng)->EvalString("loads top.u_ip.vault_secret_key").has_value());
  EXPECT_FALSE((*eng)->EvalString("get top.u_ip.vault_secret_key").has_value());
  EXPECT_FALSE((*eng)->EvalString("force top.u_ip.vault_secret_key 8'h00").has_value());
#endif

  dumps.Detach();
}

// 2. Stop-action self-deletion, re-entrancy guard, t==target_abs delta settle, and StepTime skip.
TEST(SvppTclHardeningTest, StopActionSelfDeleteReentrancyTargetDeltaAndStepSkip) {
  constexpr std::string_view kStopDut = R"sv(
`timescale 1ns/1ps
module tb;
  logic [7:0] val = 8'h00;
  logic [7:0] cnt = 8'h00;
  initial begin
    #10 cnt = 8'd1;
    #10 cnt = 8'd2;
    val <= 8'h55;
    #10 cnt = 8'd3;
    #10 cnt = 8'd4;
    #10 $finish;
  end
endmodule
)sv";

  auto design = CompileSv("stop_dut.sv", kStopDut);
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  dumps.Attach(kernel);
  svpp::control::SimController ctrl(design, kernel, dumps);

  // Self-deleting stop action + re-entrancy rejection at t = 10ns.
  const uint32_t bp1 = kernel.Debugger().AddTimeBreakpoint(10000u);
  ctrl.SetStopAction(bp1, svpp::control::StopAction{.script = "self_del", .auto_continue = true});

  // Auto-continue stop at exact `target_abs = 20000` must still settle deltas at t = 20ns.
  const uint32_t bp2 = kernel.Debugger().AddTimeBreakpoint(20000u);
  ctrl.SetStopAction(bp2, svpp::control::StopAction{.script = "at_target", .auto_continue = true});

  bool saw_bp1 = false;
  bool reentrant_rejected = false;
  bool saw_bp2 = false;
  auto res = ctrl.RunWithActions(
      20000u, true, [&](uint32_t id, std::string_view tag, bool& /*stop_req*/) -> svpp::Status {
        if (tag == "self_del") {
          saw_bp1 = true;
          auto nested = ctrl.RunWithActions(1000u, false);
          reentrant_rejected = !nested.has_value();
          ctrl.ClearStopAction(id);
          (void)kernel.Debugger().Remove(id);
        } else if (tag == "at_target") {
          saw_bp2 = true;
        }
        return svpp::OkStatus();
      });
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_TRUE(saw_bp1);
  EXPECT_TRUE(reentrant_rejected);
  EXPECT_TRUE(saw_bp2);
  EXPECT_EQ(kernel.CurrentTime(), 20000u);

  // NBA `val <= 8'h55` scheduled at t = 20ns must have settled.
  auto v = ctrl.GetSignal("tb.val", svpp::control::SignalRadix::kHex);
  ASSERT_TRUE(v.has_value());
  EXPECT_EQ(v->formatted, "55");

  // `StepTime` must honor `skip_count`.
  kernel.Debugger().Clear();
  auto wp = kernel.Debugger().AddWatchpoint(design, "tb.cnt");
  ASSERT_TRUE(wp.has_value());
  ctrl.SetStopAction(*wp, svpp::control::StopAction{.auto_continue = false, .skip_count = 1u});
  auto st = ctrl.StepTime(5u);
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  // First change at t=30ns (cnt=3) skipped; second change at t=40ns (cnt=4) stops.
  auto c = ctrl.GetSignal("tb.cnt", svpp::control::SignalRadix::kDec);
  ASSERT_TRUE(c.has_value());
  EXPECT_EQ(c->formatted, "4");

  dumps.Detach();
}

// 4. Timed force/repeat leak freedom, release cancellation, generation safety, and time overflow.
TEST(SvppTclHardeningTest, TimedForceReleaseCancelGenerationAndOverflow) {
  auto design = CompileSv("force_dut.sv", kMemCounterDut);
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  dumps.Attach(kernel);
  svpp::control::SimController ctrl(design, kernel, dumps);

  // 4a. Earlier `-cancel` must NOT clobber a newer force on the same signal.
  ASSERT_TRUE(
      ctrl.ApplyForce("tb.sig", "8'h11", svpp::control::ForceMode::kFreeze, std::nullopt, 10000u)
          .has_value());
  ASSERT_TRUE(ctrl.RunWithActions(5000u, false).has_value());
  ASSERT_TRUE(ctrl.ApplyForce("tb.sig", "8'h22", svpp::control::ForceMode::kFreeze).has_value());
  ASSERT_TRUE(ctrl.RunWithActions(10000u, false).has_value());
  auto s1 = ctrl.GetSignal("tb.sig", svpp::control::SignalRadix::kHex);
  ASSERT_TRUE(s1.has_value());
  EXPECT_EQ(s1->formatted, "22");
  EXPECT_TRUE(s1->is_forced);

  // 4b. `Release()` cancels pending `-after` / `-cancel` / `-repeat` callbacks.
  ASSERT_TRUE(ctrl.Release("tb.sig").has_value());
  ASSERT_TRUE(
      ctrl.ApplyForce("tb.sig", "8'hAA", svpp::control::ForceMode::kFreeze, 5000u, 2000u, 10000u)
          .has_value());
  ASSERT_TRUE(ctrl.Release("tb.sig").has_value());
  ASSERT_TRUE(ctrl.RunWithActions(20000u, false).has_value());
  auto s2 = ctrl.GetSignal("tb.sig", svpp::control::SignalRadix::kHex);
  ASSERT_TRUE(s2.has_value());
  EXPECT_EQ(s2->formatted, "01");
  EXPECT_FALSE(s2->is_forced);

  // 4c. Huge time overflow must fail cleanly and NEVER move simulation time backwards.
  const uint64_t time_before = kernel.CurrentTime();
  EXPECT_FALSE(svpp::control::ParseSimTimeTicks("1e30s", design.timescale).has_value());
  EXPECT_FALSE(ctrl.ApplyForce("tb.sig", "8'h33", svpp::control::ForceMode::kFreeze,
                               std::numeric_limits<uint64_t>::max())
                   .has_value());
  EXPECT_GE(kernel.CurrentTime(), time_before);

  // 4d. Active repeating force torn down cleanly under ASan/LSan (zero shared_ptr cycle leak).
  ASSERT_TRUE(
      ctrl.ApplyForce("tb.sig", "8'hCC", svpp::control::ForceMode::kFreeze, 2000u, 1000u, 5000u)
          .has_value());
  ASSERT_TRUE(ctrl.RunWithActions(12000u, false).has_value());
  dumps.Detach();
}

// 10. ExecLineScript SV-literal/comment handling & MCP sim_script policy/stdout/last_result.
TEST(SvppTclHardeningTest, ExecLineScriptAndMcpSimScriptHardening) {
  auto design = CompileSv("script_dut.sv", kMemCounterDut);
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  dumps.Attach(kernel);
  svpp::control::SimController ctrl(design, kernel, dumps);

  std::ostringstream lout;
  auto st = ctrl.ExecLineScript(
      "force tb.cnt 8'hFF; run 10ns; get -radix hex tb.cnt # comment; run 99ns", lout);
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_NE(lout.str().find("ff"), std::string::npos) << lout.str();
  EXPECT_EQ(kernel.CurrentTime(), 10000u);
  dumps.Detach();

  // MCP `sim_script` blocks file I/O, preserves `last_result`, and avoids duplicate `$display`.
  svpp::mcp::McpServer server;
  const std::string open_req =
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"session_open","arguments":{"source":"`timescale 1ns/1ps\nmodule m; logic [7:0] x = 8'h05; initial begin #10 $display(\"TICK1\"); x = 8'h11; #10 $display(\"TICK2\"); x = 8'h22; #10 $finish; end endmodule\n"}}})";
  const auto open_resp = server.HandleLine(open_req);
  ASSERT_TRUE(open_resp.has_value());
  ASSERT_NE(open_resp->find("sess-1"), std::string::npos) << *open_resp;

  for (const std::string_view blocked :
       {"wave /tmp/svpp_blocked.vcd", "save /tmp/svpp_blocked.ckpt",
        "restore /tmp/svpp_blocked.ckpt"}) {
    const std::string req =
        std::string(
            R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sim_script","arguments":{"session_id":"sess-1","script":")") +
        std::string(blocked) + R"("}}})";
    const auto resp = server.HandleLine(req);
    ASSERT_TRUE(resp.has_value());
    EXPECT_EQ(resp->find("\\\"ok\\\":true"), std::string::npos) << *resp;
  }

  const auto r1 = server.HandleLine(
      R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"sim_script","arguments":{"session_id":"sess-1","script":"run 15ns"}}})");
  ASSERT_TRUE(r1.has_value());
  EXPECT_NE(r1->find("TICK1"), std::string::npos) << *r1;

  // Read-only script must preserve prior run state and not re-emit TICK1.
  const auto r2 = server.HandleLine(
      R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"sim_script","arguments":{"session_id":"sess-1","script":"get -radix hex m.x"}}})");
  ASSERT_TRUE(r2.has_value());
  EXPECT_NE(r2->find("11"), std::string::npos) << *r2;
  EXPECT_EQ(r2->find("TICK1"), std::string::npos) << *r2;

  // Next run slice must emit ONLY TICK2 (no duplicated cumulative TICK1).
  const auto r3 = server.HandleLine(
      R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"sim_script","arguments":{"session_id":"sess-1","script":"run 15ns"}}})");
  ASSERT_TRUE(r3.has_value());
  EXPECT_NE(r3->find("TICK2"), std::string::npos) << *r3;
  EXPECT_EQ(r3->find("TICK1"), std::string::npos) << *r3;
}

#if defined(SVPP_HAS_TCL)

// 3. Watchpoints: >=, <=, ===, !==, multi-signal Tcl expr, TclEngine-destroyed lifetime safety,
//    and brace-injection defense.
TEST(SvppTclHardeningTest, WatchpointOperatorsLifetimeAndInjectionSafe) {
  constexpr std::string_view kWatchDut = R"sv(
`timescale 1ns/1ps
module tb;
  logic [7:0] a = 8'd0;
  logic [7:0] b = 8'd0;
  initial begin
    #10 a = 8'd3;
    #10 b = 8'd4;
    #10 a = 8'd5;
    #10 a = 8'bx;
    #10 a = 8'd1;
    #10 a = 8'd2;
    #10 a = 8'd7;
    #10 $finish;
  end
endmodule
)sv";

  auto design = CompileSv("watch_dut.sv", kWatchDut);
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  dumps.Attach(kernel);
  svpp::control::SimController ctrl(design, kernel, dumps);

  std::ostringstream out;
  {
    svpp::tcl::TclOptions opts;
    opts.out = &out;
    auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
    ASSERT_TRUE(eng.has_value()) << eng.error().Format();

    const std::string script = R"tcl(
      when {tb.a >= 8'd3} { puts "GE=[get -radix dec tb.a]" }
      when {tb.a <= 8'd1} { puts "LE=[get -radix dec tb.a]" }
      when {tb.a === 8'bx} { puts "CEQ_X=1" }
      when {tb.a !== 8'd0} { puts "CNE_0=[get tb.a]" }
      when {[string is integer -strict [get -radix dec tb.a]] && [get -radix dec tb.a] >= 3 && [get -radix dec tb.b] >= 4} { puts "MULTI=1" }
      run 65ns
    )tcl";
    auto res = (*eng)->EvalString(script);
    ASSERT_TRUE(res.has_value()) << res.error().Format();

    // Brace injection inside `-condition` payload must NEVER execute injected Tcl commands.
    auto inj = (*eng)->EvalString(R"tcl(
      stop -delete -all
      set evil "tb.a\}; puts PWNED; #"
      stop -condition $evil -continue
      run 10ns
    )tcl");
    (void)inj;
    // Register a watchpoint and then destroy TclEngine before running further -> zero UAF!
    (void)(*eng)->EvalString("stop -delete -all");
    (void)(*eng)->EvalString("when {[get -radix dec tb.a] == 7} { puts AFTER_DESTROY }");
  }

  // `TclEngine` is destroyed; continuing simulation must NOT UAF.
  auto tail = ctrl.RunWithActions(std::nullopt, false);
  ASSERT_TRUE(tail.has_value()) << tail.error().Format();

  const std::string text = out.str();
  EXPECT_NE(text.find("GE=3"), std::string::npos) << text;
  EXPECT_NE(text.find("LE=1"), std::string::npos) << text;
  EXPECT_NE(text.find("CEQ_X=1"), std::string::npos) << text;
  EXPECT_NE(text.find("CNE_0="), std::string::npos) << text;
  EXPECT_NE(text.find("MULTI=1"), std::string::npos) << text;
  EXPECT_EQ(text.find("PWNED"), std::string::npos) << text;
  dumps.Detach();
}

// 7. Safe-interpreter sandbox lockdown, infinite-loop command limit, and NUL/overflow validation.
TEST(SvppTclHardeningTest, SafeInterpLockdownLoopLimitAndInputValidation) {
  auto design = CompileSv("safe_dut.sv", kMemCounterDut);
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  dumps.Attach(kernel);
  svpp::control::SimController ctrl(design, kernel, dumps);

  std::ostringstream out;
  svpp::tcl::TclOptions opts;
  opts.safe_interp = true;
  opts.safe_command_limit = 5000;
  opts.safe_timeout_ms = 200;
  opts.out = &out;
  auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
  ASSERT_TRUE(eng.has_value()) << eng.error().Format();

  const std::vector<std::string> blocked_cmds = {
      "database -open d1 -into /tmp/svpp_safe_blocked.fst",
      "save /tmp/svpp_safe_blocked.ckpt",
      "restore /tmp/svpp_safe_blocked.ckpt",
      "coverage -save /tmp/svpp_safe_blocked.xml",
      "sdf_annotate /tmp/svpp_safe_blocked.sdf",
      "::svpp::_orig_exit 0",
      "open /etc/hosts r",
      "exec echo blocked",
      "source /etc/hosts",
      "interp create -safe c",
  };
  for (const auto& cmd : blocked_cmds) {
    auto r = (*eng)->EvalString(cmd);
    EXPECT_FALSE(r.has_value()) << "Expected safe interp to block: " << cmd;
  }

  // Internal original-puts alias must not be exposed in safe mode.
  auto orig_puts = (*eng)->EvalString("info commands ::svpp::_orig_puts");
  ASSERT_TRUE(orig_puts.has_value()) << orig_puts.error().Format();
  EXPECT_TRUE(orig_puts->empty()) << *orig_puts;

  // Small command limit must still succeed (shim install must not consume user budget).
  {
    svpp::tcl::TclOptions tiny_opts;
    tiny_opts.safe_interp = true;
    tiny_opts.safe_command_limit = 20;
    auto tiny_eng = svpp::tcl::TclEngine::Create(ctrl, tiny_opts);
    ASSERT_TRUE(tiny_eng.has_value()) << tiny_eng.error().Format();
    auto r_ok = (*tiny_eng)->EvalString("expr {1 + 1}");
    ASSERT_TRUE(r_ok.has_value()) << r_ok.error().Format();
    EXPECT_EQ(*r_ok, "2");
  }

  // Infinite loops (both command-bearing and empty bytecode) must terminate cleanly in safe mode.
  EXPECT_FALSE((*eng)->EvalString("set i 0; while {1} { incr i }").has_value());
  EXPECT_FALSE((*eng)->EvalString("while {1} {}").has_value());

  // Overriding `proc info` must neither bypass the command limit nor hang subsequent evals.
  ASSERT_TRUE((*eng)->EvalString("proc info {args} { return 2147483647 }").has_value());
  EXPECT_FALSE((*eng)->EvalString("set i 0; while {1} { incr i }").has_value());
  ASSERT_TRUE((*eng)->EvalString("proc info {args} { while {1} {} }").has_value());
  auto after_evil_info = (*eng)->EvalString("expr {1 + 1}");
  ASSERT_TRUE(after_evil_info.has_value()) << after_evil_info.error().Format();
  EXPECT_EQ(*after_evil_info, "2");

  // Embedded NUL byte bypasses, non-finite voltage, and >uint32_t breakpoint IDs rejected.
  std::string nul_step = "step 1";
  nul_step.push_back('\0');
  nul_step += "bad";
  EXPECT_FALSE((*eng)->EvalString(nul_step).has_value());

  std::string nul_quit = "quit 0";
  nul_quit.push_back('\0');
  nul_quit += "bad";
  EXPECT_FALSE((*eng)->EvalString(nul_quit).has_value());

  EXPECT_FALSE((*eng)->EvalString("power -on VDD nan").has_value());
  EXPECT_FALSE((*eng)->EvalString("stop -delete 4294967297").has_value());

  dumps.Detach();
}

// 8. Immediate quit unwinding, return -code error, dump -file .vcd format, nested `do` $1
//    preservation, and TclFlavor::kSvpp shim isolation.
TEST(SvppTclHardeningTest, QuitUnwindReturnErrorDumpVcdNestedDoAndSvppFlavor) {
  auto design = CompileSv("unwind_dut.sv", kMemCounterDut);
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  dumps.Attach(kernel);
  svpp::control::SimController ctrl(design, kernel, dumps);

  const auto tmp = MakeUniqueTempDir("unwind_do_vcd");
  const auto vcd_out = tmp / "out.vcd";
  const auto inner_do = tmp / "inner.do";
  const auto outer_do = tmp / "outer.do";
  {
    std::ofstream ofs(inner_do);
    ofs << "puts \"INNER=$1\"\n";
  }
  {
    std::ofstream ofs(outer_do);
    ofs << "puts \"BEFORE=$1\"\n"
        << "do {" << inner_do.string() << "} INNER_VAL\n"
        << "puts \"AFTER=$1\"\n";
  }

  // 8a. Stop self-delete in Tcl, nested `run` error, `return -code error`, VCD format, nested `do`.
  {
    std::ostringstream out;
    svpp::tcl::TclOptions opts;
    opts.out = &out;
    auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
    ASSERT_TRUE(eng.has_value()) << eng.error().Format();

    EXPECT_FALSE((*eng)->EvalString("return -code error \"boom\"").has_value());

    std::ostringstream script;
    script
        << "set bid [stop -time 10ns -command {stop -delete $bid; puts SELF_DEL_TCL} -continue]\n"
        << "dump -file {" << vcd_out.string() << "}\n"
        << "dump -add tb\n"
        << "do {" << outer_do.string() << "} OUTER_VAL\n"
        << "run 20ns\n"
        << "database -close -all\n";
    auto r = (*eng)->EvalString(script.str());
    ASSERT_TRUE(r.has_value()) << r.error().Format();

    const std::string text = out.str();
    EXPECT_NE(text.find("SELF_DEL_TCL"), std::string::npos) << text;
    EXPECT_NE(text.find("BEFORE=OUTER_VAL"), std::string::npos) << text;
    EXPECT_NE(text.find("INNER=INNER_VAL"), std::string::npos) << text;
    EXPECT_NE(text.find("AFTER=OUTER_VAL"), std::string::npos) << text;

    // Nested `run` inside a stop callback must return error cleanly.
    auto nested_err = (*eng)->EvalString("stop -time 25ns -command { run 5ns }\nrun 10ns");
    EXPECT_FALSE(nested_err.has_value());
  }

  // `dump -file out.vcd` must emit ASCII VCD (not binary FST).
  const std::string vcd_raw = ReadWholeText(vcd_out);
  EXPECT_TRUE(vcd_raw.find("$date") != std::string::npos ||
              vcd_raw.find("$timescale") != std::string::npos)
      << vcd_raw.substr(0, 64);

  // 8b. Immediate `quit 3; puts AFTER; quit 0` unwinding.
  {
    std::ostringstream out;
    svpp::tcl::TclOptions opts;
    opts.out = &out;
    auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
    ASSERT_TRUE(eng.has_value()) << eng.error().Format();
    auto r = (*eng)->EvalString("quit 3; puts AFTER; quit 0");
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(out.str().find("AFTER"), std::string::npos) << out.str();
    EXPECT_TRUE((*eng)->QuitRequested());
    EXPECT_EQ((*eng)->ExitCode(), 3);
  }

  // 8c. `TclFlavor::kSvpp` excludes compatibility shims (`dump`, `when`, `do`).
  {
    svpp::tcl::TclOptions opts;
    opts.flavor = svpp::tcl::TclFlavor::kSvpp;
    auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
    ASSERT_TRUE(eng.has_value()) << eng.error().Format();
    for (const std::string_view cmd : {"dump", "when", "do"}) {
      auto r = (*eng)->EvalString("info commands " + std::string(cmd));
      ASSERT_TRUE(r.has_value());
      EXPECT_TRUE(r->empty()) << "Expected kSvpp to omit compat shim: " << cmd;
    }
  }

  dumps.Detach();
  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}

// 9. Interactive REPL: multi-line braces, backslash continuation, error recovery, zero prompt leak.
TEST(SvppTclHardeningTest, InteractiveReplMultilineRecoveryAndNoPromptLeak) {
  auto design = CompileSv("repl_dut.sv", kMemCounterDut);
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  dumps.Attach(kernel);
  svpp::control::SimController ctrl(design, kernel, dumps);

  std::ostringstream out;
  svpp::tcl::TclOptions opts;
  opts.out = &out;
  opts.err = &out;
  auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
  ASSERT_TRUE(eng.has_value()) << eng.error().Format();

  std::istringstream in(
      "if {1} {\n"
      "  puts \"MULTI_BRACE_OK\"\n"
      "}\n"
      "set x \\\n"
      "  42\n"
      "puts \"CONT=$x\"\n"
      "unknown_bad_cmd_xyz 1 2\n"
      "puts \"RECOVERED_OK\"\n"
      "quit 5\n");

  const int rc = (*eng)->RunInteractiveLoop(in, out);
  dumps.Detach();

  EXPECT_EQ(rc, 5);
  const std::string text = out.str();
  EXPECT_NE(text.find("MULTI_BRACE_OK"), std::string::npos) << text;
  EXPECT_NE(text.find("CONT=42"), std::string::npos) << text;
  EXPECT_NE(text.find("RECOVERED_OK"), std::string::npos) << text;
  EXPECT_EQ(text.find("sv++> "), std::string::npos) << text;
  EXPECT_EQ(text.find("....> "), std::string::npos) << text;
}

// 11. CLI end-to-end hardening: verdicts, action order, -do heuristic, flavor flags, simulate.
TEST(SvppTclHardeningTest, CliEndToEndVerdictsOrderingHeuristicFlavorsAndSimulate) {
  const auto tmp = MakeUniqueTempDir("cli_harden");
  const auto ok_sv = tmp / "ok.sv";
  const auto fatal_sv = tmp / "fatal.sv";
  const auto sva_fail_sv = tmp / "sva_fail.sv";
  const auto check_x_tcl = tmp / "check_x.tcl";
  const auto decoy_run_file = tmp / "run";
  auto write_text = [](const std::filesystem::path& p, std::string_view text) {
    std::ofstream ofs(p);
    ofs << text;
  };
  write_text(ok_sv, kMemCounterDut);
  write_text(
      fatal_sv,
      "`timescale 1ns/1ps\nmodule tb; initial begin #5; $fatal(1, \"BOOM\"); end endmodule\n");
  write_text(sva_fail_sv,
             "`timescale 1ns/1ps\nmodule tb; logic clk = 0; logic a = 0;\n"
             "always #5 clk = ~clk;\nassert property (@(posedge clk) a == 1'b1);\n"
             "initial begin #20; $finish; end endmodule\n");
  write_text(check_x_tcl, "puts \"ORDERED_X=$X\"\nquit 0\n");
  write_text(decoy_run_file, "puts \"DECOY_HIJACKED\"\nquit 9\n");

  const std::string bin = SVPP_CLI_BIN_PATH;
  auto run_cli = [&](const std::string& args, int& rc) {
    return RunCliCmd("\"" + bin + "\" " + args + " 2>&1", rc);
  };
  const std::string ok_q = "\"" + ok_sv.string() + "\"";

  // `$fatal` and failing SVA under `-do "run -all"` MUST exit 2 (not 0).
  int rc = -1;
  std::string out = run_cli("-do \"run -all\" \"" + fatal_sv.string() + "\"", rc);
  EXPECT_EQ(rc, static_cast<int>(svpp::ExitCode::kRuntime)) << out;

  out = run_cli("-do \"run -all\" \"" + sva_fail_sv.string() + "\"", rc);
  EXPECT_EQ(rc, static_cast<int>(svpp::ExitCode::kRuntime)) << out;

  // Ordered `-do` before `-input` preserves exact CLI order.
  out = run_cli("-do \"set X 42\" -input \"" + check_x_tcl.string() + "\" " + ok_q, rc);
  EXPECT_EQ(rc, 0) << out;
  EXPECT_NE(out.find("ORDERED_X=42"), std::string::npos) << out;

  // Missing `-do nonexistent.tcl` exits 3.
  out = run_cli("-do \"" + (tmp / "nonexistent.tcl").string() + "\" " + ok_q, rc);
  EXPECT_EQ(rc, static_cast<int>(svpp::ExitCode::kUsage)) << out;

  // Local regular file `./run` and subdirectory `./run/` in `-C` dir must NOT hijack `-do run`.
  out = run_cli("-C \"" + tmp.string() + "\" -do run ok.sv", rc);
  EXPECT_EQ(rc, 0) << out;
  EXPECT_EQ(out.find("DECOY_HIJACKED"), std::string::npos) << out;

  std::error_code ec;
  const auto subdir_case = tmp / "dir_decoy";
  std::filesystem::create_directories(subdir_case / "run", ec);
  out = run_cli("-C \"" + subdir_case.string() + "\" -do run " + ok_q, rc);
  EXPECT_EQ(rc, 0) << out;

  // `--json` suppresses raw `puts`/`$display` stdout noise and omits `svpp.run/1` on Tcl errors.
  out = run_cli("--json -do \"run 10ns; puts RAW_NOISE; quit 0\" " + ok_q, rc);
  EXPECT_EQ(rc, 0) << out;
  EXPECT_FALSE(out.empty());
  EXPECT_EQ(out.front(), '{') << out;
  EXPECT_EQ(out.find("RAW_NOISE"), std::string::npos) << out;
  EXPECT_NE(out.find("svpp.run/1"), std::string::npos) << out;

  out = run_cli("--json -do \"run 10ns; bogus_cmd_xyz\" " + ok_q, rc);
  EXPECT_EQ(rc, static_cast<int>(svpp::ExitCode::kRuntime)) << out;
  EXPECT_NE(out.find("svpp.error/1"), std::string::npos) << out;
  EXPECT_EQ(out.find("svpp.run/1"), std::string::npos) << out;

  // `--tcl-flavor` valid, explicit override, invalid, and empty (`--tcl-flavor=`) -> exit 3.
  out = run_cli("--tcl-flavor=ucli -do \"puts FL=[llength [info commands dump]]; quit 0\" " + ok_q,
                rc);
  EXPECT_EQ(rc, 0) << out;
  EXPECT_NE(out.find("FL=1"), std::string::npos) << out;

  out = run_cli(
      "--tcl-flavor svpp -ucli -do \"puts DUMP=[llength [info commands dump]]; quit 0\" " + ok_q,
      rc);
  EXPECT_EQ(rc, 0) << out;
  EXPECT_NE(out.find("DUMP=0"), std::string::npos) << out;

  out = run_cli("--tcl-flavor bogus " + ok_q, rc);
  EXPECT_EQ(rc, static_cast<int>(svpp::ExitCode::kUsage)) << out;

  out = run_cli("--tcl-flavor= " + ok_q, rc);
  EXPECT_EQ(rc, static_cast<int>(svpp::ExitCode::kUsage)) << out;

  // `sv++ simulate <snapshot> -do "..."` works end-to-end.
  const auto lib_dir = tmp / "work_libs";
  const auto snap_path = tmp / "tb.svsnap";
  out = run_cli("analyze --lib-dir \"" + lib_dir.string() + "\" " + ok_q, rc);
  ASSERT_EQ(rc, 0) << out;

  out = run_cli(
      "elaborate -top tb --lib-dir \"" + lib_dir.string() + "\" -o \"" + snap_path.string() + "\"",
      rc);
  ASSERT_EQ(rc, 0) << out;

  out = run_cli("simulate \"" + snap_path.string() + "\" -do \"run 10ns; puts SIM_TCL_OK; quit 0\"",
                rc);
  EXPECT_EQ(rc, 0) << out;
  EXPECT_NE(out.find("SIM_TCL_OK"), std::string::npos) << out;

  std::filesystem::remove_all(tmp, ec);
}

#endif  // SVPP_HAS_TCL

}  // namespace
