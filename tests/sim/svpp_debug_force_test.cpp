#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/debug_control.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using namespace svpp;
using namespace svpp::sim;

TEST(SvppDebugForceTest, ForceOverridesContinuousAndProceduralAndReevaluatesOnRelease) {
  const std::string sv = R"(
module top;
  logic [7:0] a = 8'h10;
  logic [7:0] b = 8'h05;
  wire [7:0] sum;
  assign sum = a + b;
  logic [7:0] r = 8'h00;

  initial begin
    #10;
    r = 8'hAA;
    a = 8'h20;
    #10;
    r = 8'hBB;
    b = 8'h07;
    #10;
    $finish;
  end
endmodule
)";
  auto design = frontend::CompileString("force_test.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  // Step to t=0 settled (sum = 0x15)
  auto r0 = kernel.RunUntil(5);
  ASSERT_TRUE(r0.has_value()) << r0.error().Format();
  const auto sid_sum = design->FindSignal("top.sum");
  const auto sid_r = design->FindSignal("top.r");
  ASSERT_TRUE(sid_sum.has_value());
  ASSERT_TRUE(sid_r.has_value());
  EXPECT_EQ(kernel.State().ReadEffective(*sid_sum)->ToU64(), 0x15u);

  // Force both continuous-assign `sum` and procedural `r`.
  ASSERT_TRUE(kernel.ForceSignal("top.sum", Logic4::FromU64(8, 0xFFu)).has_value());
  ASSERT_TRUE(kernel.ForceSignal("top.r", Logic4::FromU64(8, 0x42u)).has_value());
  EXPECT_EQ(kernel.ActiveForces().size(), 2u);
  EXPECT_EQ(kernel.State().ReadEffective(*sid_sum)->ToU64(), 0xFFu);
  EXPECT_EQ(kernel.State().ReadEffective(*sid_r)->ToU64(), 0x42u);

  // Advance past t=10 where `r = 0xAA; a = 0x20;` executes — active force must override both!
  auto r1 = kernel.RunUntil(15);
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  EXPECT_EQ(kernel.State().ReadEffective(*sid_sum)->ToU64(), 0xFFu);
  EXPECT_EQ(kernel.State().ReadEffective(*sid_r)->ToU64(), 0x42u);

  // Release `sum` -> continuous assign `a + b` = 0x20 + 0x05 = 0x25 must take effect cleanly!
  ASSERT_TRUE(kernel.ReleaseSignal("top.sum").has_value());
  EXPECT_EQ(kernel.ActiveForces().size(), 1u);
  auto r2 = kernel.StepDelta(1);
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(kernel.State().ReadEffective(*sid_sum)->ToU64(), 0x25u);

  // Release `r` -> underlying procedural value `0xAA` restored, then t=20 sets `r=0xBB, b=0x07`.
  ASSERT_TRUE(kernel.ReleaseSignal("top.r").has_value());
  EXPECT_EQ(kernel.State().ReadEffective(*sid_r)->ToU64(), 0xAAu);
  auto r3 = kernel.Run();
  ASSERT_TRUE(r3.has_value());
  EXPECT_EQ(kernel.State().ReadEffective(*sid_r)->ToU64(), 0xBBu);
  EXPECT_EQ(kernel.State().ReadEffective(*sid_sum)->ToU64(), 0x27u);
}

TEST(SvppDebugForceTest, DepositIsOneShotUntilNextDriverWrite) {
  const std::string sv = R"(
module top;
  logic [7:0] reg_x = 8'h01;
  initial begin
    #10;
    #10 reg_x = 8'h99;
    #10 $finish;
  end
endmodule
)";
  auto design = frontend::CompileString("deposit_test.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  ASSERT_TRUE(kernel.RunUntil(5).has_value());
  const auto sid = design->FindSignal("top.reg_x");
  ASSERT_TRUE(sid.has_value());
  EXPECT_EQ(kernel.State().ReadEffective(*sid)->ToU64(), 0x01u);

  ASSERT_TRUE(kernel.DepositSignal("top.reg_x", Logic4::FromU64(8, 0x77u)).has_value());
  EXPECT_FALSE(kernel.State().IsForced(*sid));
  EXPECT_EQ(kernel.State().ReadEffective(*sid)->ToU64(), 0x77u);

  // Persists across t=10 (no write to reg_x).
  ASSERT_TRUE(kernel.RunUntil(15).has_value());
  EXPECT_EQ(kernel.State().ReadEffective(*sid)->ToU64(), 0x77u);

  // Overwritten by normal driver at t=20.
  ASSERT_TRUE(kernel.Run().has_value());
  EXPECT_EQ(kernel.State().ReadEffective(*sid)->ToU64(), 0x99u);
}

TEST(SvppDebugForceTest, SvProceduralForceAndReleaseContinuousAssign) {
  const std::string sv = R"(
module top;
  logic [7:0] x = 8'd10;
  wire [7:0] y;
  assign y = x + 8'd1;
  initial begin
    #5;
    $display("t=%0t y=%0d", $time, y);
    force y = 8'd99;
    #5;
    x = 8'd20;
    #5;
    $display("t=%0t y=%0d", $time, y);
    release y;
    #5;
    $display("t=%0t y=%0d", $time, y);
    $finish;
  end
endmodule
)";
  auto design = frontend::CompileString("sv_force.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("t=5 y=11"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("t=15 y=99"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("t=20 y=21"), std::string::npos);
}

TEST(SvppDebugForceTest, LineTimeAndWatchBreakpointsWithResumeAndDisable) {
  const std::string sv = R"(module top;
  logic clk = 0;
  logic [7:0] cnt = 0;
  always #5 clk = ~clk;
  always @(posedge clk) begin
    cnt <= cnt + 8'd1;
  end
  initial begin
    #100;
    $display("DONE cnt=%0d", cnt);
    $finish;
  end
endmodule
)";
  auto design = frontend::CompileString("/proj/rtl/bp_test.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  const auto sid_cnt = design->FindSignal("top.cnt");
  ASSERT_TRUE(sid_cnt.has_value());

  // 1. Line breakpoint by basename on line 6 (`cnt <= cnt + 8'd1;`).
  const uint32_t bp_line = kernel.Debugger().AddLineBreakpoint("bp_test.sv", 6);
  // 2. Time breakpoint at @23 (between scheduled 5ns ticks!).
  const uint32_t bp_time = kernel.Debugger().AddTimeBreakpoint(23);
  // 3. Value-filtered watchpoint: `top.cnt == 8'd4`.
  auto wp_res = kernel.Debugger().AddWatchpoint(*design, "top.cnt", Logic4::FromU64(8, 4u));
  ASSERT_TRUE(wp_res.has_value()) << wp_res.error().Format();
  const uint32_t bp_watch = *wp_res;
  EXPECT_EQ(kernel.Debugger().Breakpoints().size(), 3u);

  // First hit: line breakpoint at t=5 (first posedge clk).
  auto r1 = kernel.Run();
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  EXPECT_EQ(r1->stop_event.reason, StopReason::kBreakpointLine);
  EXPECT_EQ(r1->stop_event.breakpoint_id, bp_line);
  EXPECT_EQ(r1->end_time, 5u);
  EXPECT_EQ(kernel.State().ReadEffective(*sid_cnt)->ToU64(), 0u);  // paused BEFORE executing line 6

  // Disable line breakpoint so next run proceeds cleanly to time breakpoint @23.
  EXPECT_TRUE(kernel.Debugger().SetEnabled(bp_line, false));
  auto r2 = kernel.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(r2->stop_event.reason, StopReason::kBreakpointTime);
  EXPECT_EQ(r2->stop_event.breakpoint_id, bp_time);
  EXPECT_EQ(r2->end_time, 23u);
  EXPECT_EQ(kernel.State().ReadEffective(*sid_cnt)->ToU64(), 2u);  // posedges at t=5, 15

  // Resume -> hits watchpoint when cnt becomes 4 (at posedge t=35).
  auto r3 = kernel.Run();
  ASSERT_TRUE(r3.has_value()) << r3.error().Format();
  EXPECT_EQ(r3->stop_event.reason, StopReason::kWatchpoint);
  EXPECT_EQ(r3->stop_event.breakpoint_id, bp_watch);
  EXPECT_EQ(r3->stop_event.signal_path, "top.cnt");
  EXPECT_EQ(r3->end_time, 35u);
  EXPECT_EQ(kernel.State().ReadEffective(*sid_cnt)->ToU64(), 4u);

  // Remove watchpoint and run to $finish at t=100.
  EXPECT_TRUE(kernel.Debugger().Remove(bp_watch));
  auto r4 = kernel.Run();
  ASSERT_TRUE(r4.has_value()) << r4.error().Format();
  EXPECT_EQ(r4->stop_event.reason, StopReason::kFinished);
  EXPECT_EQ(r4->end_time, 100u);
  EXPECT_NE(r4->stdout_text.find("DONE cnt=10"), std::string::npos);
}

TEST(SvppDebugForceTest, PlusargsMatchingAndIrSysFuncExecution) {
  // Build a minimal SimDesign directly containing SysFuncKind::kTestPlusargs & kValuePlusargs
  // to verify kernel evaluation end-to-end independently of frontend lowering.
  ir::SimDesign design;
  ir::SimScope top;
  top.id = ScopeId(0);
  top.name = "top";
  top.full_path = "top";
  top.module_name = "top";

  auto add_sig = [&](const std::string& name, uint32_t w, bool sg, ir::HvlKind hvl) -> SignalId {
    const SignalId id(static_cast<uint32_t>(design.signals.size()));
    ir::SimSignal s;
    s.id = id;
    s.scope = ScopeId(0);
    s.name = name;
    s.full_path = "top." + name;
    s.width = w;
    s.is_signed = sg;
    s.four_state = true;
    s.hvl_kind = hvl;
    s.init_val = Logic4::Zero(w, sg);
    design.signals.push_back(s);
    design.InsertSignalPath(id);
    top.signals.push_back(id);
    return id;
  };

  const SignalId s_flag = add_sig("has_dbg", 32, true, ir::HvlKind::kNone);
  const SignalId s_cnt = add_sig("cnt", 32, true, ir::HvlKind::kNone);
  const SignalId s_hex = add_sig("addr", 32, false, ir::HvlKind::kNone);
  const SignalId s_str = add_sig("tname", 64, false, ir::HvlKind::kString);
  const SignalId s_miss = add_sig("miss", 32, true, ir::HvlKind::kNone);
  design.scopes.push_back(std::move(top));

  auto mk_str = [](std::string val) {
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::StringConstExpr{.value = std::move(val)}});
  };
  auto mk_sig_lval = [&](SignalId sid, uint32_t w, bool sg, ir::HvlKind hvl) {
    ir::IrLvalue lv;
    lv.target = ir::SignalLval{.signal = sid};
    lv.width = w;
    lv.is_signed = sg;
    lv.hvl_kind = hvl;
    return lv;
  };
  auto mk_assign_sysfunc = [&](SignalId dst, ir::SysFuncIrExpr sf) {
    ir::AssignIrStmt as;
    as.non_blocking = false;
    as.lhs = mk_sig_lval(dst, 32, true, ir::HvlKind::kNone);
    as.rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(sf)});
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(as)});
  };

  ir::BlockIrStmt blk;
  {
    ir::SysFuncIrExpr sf;
    sf.kind = ir::SysFuncKind::kTestPlusargs;
    sf.args.push_back(mk_str("DEBUG"));
    blk.stmts.push_back(mk_assign_sysfunc(s_flag, std::move(sf)));
  }
  {
    ir::SysFuncIrExpr sf;
    sf.kind = ir::SysFuncKind::kValuePlusargs;
    sf.args.push_back(mk_str("COUNT=%d"));
    sf.args.push_back(
        std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::SignalReadExpr{.signal = s_cnt}}));
    sf.arg_lvals.push_back(std::nullopt);
    sf.arg_lvals.push_back(mk_sig_lval(s_cnt, 32, true, ir::HvlKind::kNone));
    blk.stmts.push_back(mk_assign_sysfunc(s_miss, std::move(sf)));
  }
  {
    ir::SysFuncIrExpr sf;
    sf.kind = ir::SysFuncKind::kValuePlusargs;
    sf.args.push_back(mk_str("ADDR=%h"));
    sf.args.push_back(
        std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::SignalReadExpr{.signal = s_hex}}));
    sf.arg_lvals.push_back(std::nullopt);
    sf.arg_lvals.push_back(mk_sig_lval(s_hex, 32, false, ir::HvlKind::kNone));
    blk.stmts.push_back(mk_assign_sysfunc(s_miss, std::move(sf)));
  }
  {
    ir::SysFuncIrExpr sf;
    sf.kind = ir::SysFuncKind::kValuePlusargs;
    sf.args.push_back(mk_str("UVM_TESTNAME=%s"));
    sf.args.push_back(
        std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::SignalReadExpr{.signal = s_str}}));
    sf.arg_lvals.push_back(std::nullopt);
    sf.arg_lvals.push_back(mk_sig_lval(s_str, 64, false, ir::HvlKind::kString));
    blk.stmts.push_back(mk_assign_sysfunc(s_miss, std::move(sf)));
  }
  {
    ir::SysFuncIrExpr sf;
    sf.kind = ir::SysFuncKind::kTestPlusargs;
    sf.args.push_back(mk_str("NONEXISTENT"));
    blk.stmts.push_back(mk_assign_sysfunc(s_miss, std::move(sf)));
  }

  ir::SimProcess init;
  init.id = ProcessId(0);
  init.scope = ScopeId(0);
  init.kind = ir::SimProcessKind::kInitial;
  init.body = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(blk)});
  design.processes.push_back(std::move(init));

  RunOptions opts;
  opts.plusargs = {"DEBUG_MODE", "COUNT=-42", "ADDR=dead_beef", "UVM_TESTNAME=alu_smoke"};
  Kernel kernel(design, opts);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_EQ(kernel.State().ReadEffective(s_flag)->ToU64(), 1u);
  EXPECT_EQ(static_cast<int32_t>(kernel.State().ReadEffective(s_cnt)->ToU64().value()), -42);
  EXPECT_EQ(kernel.State().ReadEffective(s_hex)->ToU64(), 0xDEAD'BEEFu);
  EXPECT_EQ(kernel.State().ReadEffective(s_miss)->ToU64(), 0u);
  const auto str_v = kernel.ValuePlusarg("UVM_TESTNAME=%s", 64, false);
  ASSERT_TRUE(str_v.has_value());
  EXPECT_TRUE(str_v->is_string);
  EXPECT_EQ(str_v->str, "alu_smoke");
}

TEST(SvppDebugForceTest, ConsecutiveStepTimeAdvancesTimestamps) {
  const std::string sv = R"(
module top;
  logic clk = 0;
  logic [7:0] cnt = 0;
  always #5 clk = ~clk;
  always @(posedge clk) cnt <= cnt + 8'd1;
  initial #50 $finish;
endmodule
)";
  auto design = frontend::CompileString("step_time.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  std::vector<uint64_t> times;
  for (int i = 0; i < 4; ++i) {
    auto r = kernel.StepTime(1);
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(r->stop_event.reason, StopReason::kStepComplete);
    times.push_back(r->end_time);
  }
  ASSERT_EQ(times.size(), 4u);
  EXPECT_EQ(times[0], 0u);
  EXPECT_EQ(times[1], 5u);
  EXPECT_EQ(times[2], 10u);
  EXPECT_EQ(times[3], 15u);
}

TEST(SvppDebugForceTest, BreakpointMidAlwaysCombResumesWithoutRestarting) {
  const std::string sv = R"(module top;
  logic [7:0] in_a = 8'd1;
  logic [7:0] stage1 = 0;
  logic [7:0] stage2 = 0;
  always_comb begin
    stage1 = in_a + 8'd10;
    stage2 = stage1 + 8'd20;
  end
  initial begin
    #10 in_a = 8'd5;
    #10 $finish;
  end
endmodule
)";
  auto design = frontend::CompileString("comb_bp.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  const auto s1 = design->FindSignal("top.stage1");
  const auto s2 = design->FindSignal("top.stage2");
  ASSERT_TRUE(s1.has_value());
  ASSERT_TRUE(s2.has_value());

  // Breakpoint on line 7 (`stage2 = stage1 + 8'd20;`) inside `always_comb`.
  const uint32_t bp = kernel.Debugger().AddLineBreakpoint("comb_bp.sv", 7);

  auto r1 = kernel.Run();
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  EXPECT_EQ(r1->stop_event.reason, StopReason::kBreakpointLine);
  EXPECT_EQ(r1->stop_event.breakpoint_id, bp);
  EXPECT_EQ(r1->end_time, 0u);
  // Line 6 already ran (stage1 = 11), line 7 paused before executing (stage2 still 0).
  EXPECT_EQ(kernel.State().ReadEffective(*s1)->ToU64(), 11u);
  EXPECT_EQ(kernel.State().ReadEffective(*s2)->ToU64(), 0u);

  // Overwrite stage1 via deposit while paused mid-always_comb: if always_comb restarted from
  // statement 0, stage1 would be overwritten back to 11; resuming from line 7 must compute
  // stage2 = 100 + 20 = 120!
  ASSERT_TRUE(kernel.DepositSignal("top.stage1", Logic4::FromU64(8, 100u)).has_value());
  EXPECT_TRUE(kernel.Debugger().SetEnabled(bp, false));
  auto r2 = kernel.StepDelta(1);
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(kernel.State().ReadEffective(*s2)->ToU64(), 120u);

  auto r3 = kernel.Run();
  ASSERT_TRUE(r3.has_value()) << r3.error().Format();
  EXPECT_EQ(kernel.State().ReadEffective(*s1)->ToU64(), 15u);
  EXPECT_EQ(kernel.State().ReadEffective(*s2)->ToU64(), 35u);
}

TEST(SvppDebugForceTest, StopBatchVsInteractiveAndFinishDiagLevels) {
  // 1. Batch Kernel::Run() on `$stop` returns `StopReason::kStopped` (NOT `kFinished`).
  {
    auto design = frontend::CompileString(
        "stop_batch.sv",
        "module top; initial begin $display(\"HIT_STOP\"); $stop; $display(\"UNREACHED\"); end "
        "endmodule\n");
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    Kernel kernel(*design);
    auto r = kernel.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(r->stop_event.reason, StopReason::kStopped);
    EXPECT_FALSE(r->finished_by_system_task);
    EXPECT_EQ(r->stdout_text, "HIT_STOP\n");
  }

  // 2. Interactive `RunUntil` pauses on `$stop` with `StopReason::kDebugStop` and resumes cleanly.
  {
    auto design = frontend::CompileString("stop_interactive.sv",
                                          "module top; initial begin $display(\"BEFORE\"); $stop; "
                                          "$display(\"AFTER\"); $finish(0); end endmodule\n");
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    Kernel kernel(*design);
    auto r1 = kernel.RunUntil(100);
    ASSERT_TRUE(r1.has_value()) << r1.error().Format();
    EXPECT_EQ(r1->stop_event.reason, StopReason::kDebugStop);
    EXPECT_FALSE(kernel.IsFinished());
    EXPECT_EQ(r1->stdout_text, "BEFORE\n");

    auto r2 = kernel.RunUntil(100);
    ASSERT_TRUE(r2.has_value()) << r2.error().Format();
    EXPECT_EQ(r2->stop_event.reason, StopReason::kFinished);
    EXPECT_TRUE(r2->finished_by_system_task);
    EXPECT_EQ(r2->stdout_text, "BEFORE\nAFTER\n");
  }

  // 3. `$finish(1)` prints time/location and `$finish(2)` includes delta stats.
  {
    auto d1 = frontend::CompileString("fin1.sv", "module top; initial #5 $finish(1); endmodule\n");
    ASSERT_TRUE(d1.has_value());
    auto r1 = Kernel(*d1).Run();
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(r1->stop_event.reason, StopReason::kFinished);
    EXPECT_NE(r1->stdout_text.find("$finish called at time 5"), std::string::npos)
        << r1->stdout_text;

    auto d2 = frontend::CompileString("fin2.sv", "module top; initial #7 $finish(2); endmodule\n");
    ASSERT_TRUE(d2.has_value());
    auto r2 = Kernel(*d2).Run();
    ASSERT_TRUE(r2.has_value());
    EXPECT_NE(r2->stdout_text.find("deltas="), std::string::npos) << r2->stdout_text;
  }
}

TEST(SvppDebugForceTest, ValuePlusargsContinuesRejectsGarbageAndUvmDpiVersionArgv) {
  // 1. Continues past parse mismatches and rejects trailing garbage unless literal suffix matches.
  const std::vector<std::string> plusargs = {
      "N=bad", "N=42abc", "N=77", "U=-5", "U=12z",  "U=99",   "H=deadg",  "H=cafe",
      "B=102", "B=1011",  "O=78", "O=75", "F=1.5x", "F=2.25", "DUR=42ms",
  };
  const auto nd = MatchValuePlusarg(plusargs, "N=%d", 32, true);
  ASSERT_TRUE(nd.has_value());
  EXPECT_EQ(nd->bits.ToU64(), 77u);

  const auto nu = MatchValuePlusarg(plusargs, "U=%u", 32, false);
  ASSERT_TRUE(nu.has_value());
  EXPECT_EQ(nu->bits.ToU64(), 99u);

  const auto nh = MatchValuePlusarg(plusargs, "H=%h", 32, false);
  ASSERT_TRUE(nh.has_value());
  EXPECT_EQ(nh->bits.ToU64(), 0xcafeu);

  const auto nb = MatchValuePlusarg(plusargs, "B=%b", 8, false);
  ASSERT_TRUE(nb.has_value());
  EXPECT_EQ(nb->bits.ToU64(), 0b1011u);

  const auto no = MatchValuePlusarg(plusargs, "O=%o", 8, false);
  ASSERT_TRUE(no.has_value());
  EXPECT_EQ(no->bits.ToU64(), 075u);

  const auto nf = MatchValuePlusarg(plusargs, "F=%f", 64, false);
  ASSERT_TRUE(nf.has_value());
  EXPECT_NEAR(nf->real_val, 2.25, 1e-9);

  // Rejects trailing garbage when no valid fallback exists.
  EXPECT_FALSE(MatchValuePlusarg({"BAD=42abc"}, "BAD=%d", 32, true).has_value());
  EXPECT_FALSE(MatchValuePlusarg({"BAD=deadbeef!"}, "BAD=%h", 32, false).has_value());
  EXPECT_FALSE(MatchValuePlusarg({"BAD=3.14rad"}, "BAD=%f", 64, false).has_value());

  // Accepts literal suffix in format string (`DUR=%dms`).
  const auto dur = MatchValuePlusarg(plusargs, "DUR=%dms", 32, true);
  ASSERT_TRUE(dur.has_value());
  EXPECT_EQ(dur->bits.ToU64(), 42u);

  // 2. UVM DPI tool version ("1.15.0") and `raw_argv` vs `plusargs` fallback.
  constexpr const char* kUvmDpiSv = R"sv(
    module top;
      import "DPI-C" function string uvm_dpi_get_tool_version_c();
      import "DPI-C" function string uvm_dpi_get_next_arg_c(int init);
      initial begin
        automatic string ver = uvm_dpi_get_tool_version_c();
        automatic string a0 = uvm_dpi_get_next_arg_c(1);
        automatic string a1 = uvm_dpi_get_next_arg_c(0);
        automatic string a2 = uvm_dpi_get_next_arg_c(0);
        $display("VER=%s A0=%s A1=%s A2=%s", ver, a0, a1, a2);
        $finish;
      end
    endmodule
  )sv";
  auto design = frontend::CompileString("uvm_dpi_args.sv", kUvmDpiSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  RunOptions opts_raw;
  opts_raw.raw_argv = {"sv++", "-top", "+UVM_TESTNAME=smoke"};
  auto r_raw = Kernel(*design, opts_raw).Run();
  ASSERT_TRUE(r_raw.has_value()) << r_raw.error().Format();
  EXPECT_EQ(r_raw->stdout_text, "VER=1.15.0 A0=sv++ A1=-top A2=+UVM_TESTNAME=smoke\n");

  RunOptions opts_fb;
  opts_fb.plusargs = {"UVM_TESTNAME=fallback"};
  auto r_fb = Kernel(*design, opts_fb).Run();
  ASSERT_TRUE(r_fb.has_value()) << r_fb.error().Format();
  EXPECT_EQ(r_fb->stdout_text, "VER=1.15.0 A0=sv++ A1=+UVM_TESTNAME=fallback A2=\n");
}

TEST(SvppDebugForceTest, ClassTaskDynamicEventIffUsesWaiterThisContext) {
  constexpr const char* kSv = R"sv(
    interface bus_if(input logic clk);
      logic rst_n;
      logic [7:0] data;
    endinterface

    class driver_c;
      virtual bus_if vif;
      bit gate_en;

      function new(virtual bus_if v);
        this.vif = v;
        this.gate_en = 1'b1;
      endfunction

      task run_wait();
        @(posedge vif.clk iff vif.rst_n);
        $display("WOKE_RST t=%0t data=%0d", $time, vif.data);
        @(posedge vif.clk iff (this.gate_en && vif.data == 8'd7));
        $display("WOKE_GATE t=%0t data=%0d", $time, vif.data);
      endtask
    endclass

    module top;
      logic clk = 1'b0;
      always #5 clk = ~clk;
      bus_if u_if(clk);

      initial begin
        u_if.rst_n = 1'b0;
        u_if.data = 8'd1;
        #12;
        u_if.rst_n = 1'b1;
        u_if.data = 8'd3;
        #10;
        u_if.data = 8'd7;
        #20;
        $finish;
      end

      initial begin
        automatic driver_c drv = new(u_if);
        drv.run_wait();
      end
    endmodule
  )sv";
  auto design = frontend::CompileString("class_iff_wait.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto r = Kernel(*design).Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_EQ(r->stdout_text, "WOKE_RST t=15 data=3\nWOKE_GATE t=25 data=7\n");
}

TEST(SvppDebugForceTest, EventIffSupportsRefArgAndForkReallocInIffFunction) {
  constexpr const char* kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic en = 1'b0;
      int spawned = 0;
      always #5 clk = ~clk;

      function automatic bit spawn_and_check();
        for (int i = 0; i < 8; i = i + 1) begin
          fork
            spawned = spawned + 1;
          join_none
        end
        return 1'b1;
      endfunction

      task automatic wait_on_ref(ref logic flag);
        automatic bit local_ok = 1'b1;
        @(posedge clk iff (spawn_and_check() && local_ok && flag));
        $display("WOKE_REF t=%0t flag=%0b", $time, flag);
      endtask

      initial begin
        #12 en = 1'b1;
        #20 $finish;
      end

      initial begin
        wait_on_ref(en);
      end
    endmodule
  )sv";
  auto design = frontend::CompileString("iff_ref_fork.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto r = Kernel(*design).Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_EQ(r->stdout_text, "WOKE_REF t=15 flag=1\n");
}

TEST(SvppDebugForceTest, TransitiveChainedDynamicForcePropagatesImmediately) {
  constexpr const char* kSv = R"sv(
    interface force_chain_if;
      logic [7:0] sig;
    endinterface

    module top;
      logic [7:0] a;
      force_chain_if if1();
      force_chain_if if2();
      logic [7:0] stage3;

      initial begin
        force if1.sig = a;
        force if2.sig = if1.sig;
        force stage3 = if2.sig + 8'd1;
        #1;
        a = 8'h5A;
        $display("T1 a=%02h if1=%02h if2=%02h s3=%02h", a, if1.sig, if2.sig, stage3);
        #5;
        a = 8'hA4;
        $display("T2 a=%02h if1=%02h if2=%02h s3=%02h", a, if1.sig, if2.sig, stage3);
        release stage3;
        release if2.sig;
        release if1.sig;
        $finish;
      end
    endmodule
  )sv";
  auto design = frontend::CompileString("transitive_force.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  auto r = kernel.Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_EQ(r->stdout_text, "T1 a=5a if1=5a if2=5a s3=5b\nT2 a=a4 if1=a4 if2=a4 s3=a5\n");
}

TEST(SvppDebugForceTest, CyclicDynamicForceTerminatesAtBoundedSteps) {
  constexpr const char* kSv = R"sv(
    module top;
      logic x = 1'b0;
      logic y = 1'b0;
      logic [7:0] src = 8'h00;
      logic [7:0] mid;
      logic [7:0] dst;

      initial begin
        force x = ~y;
        force y = x;
        #1;
        $display("CYCLE_DONE");
        release x;
        release y;

        force mid = src;
        force dst = mid;
        src = 8'h3C;
        $display("POST_CYCLE mid=%02h dst=%02h", mid, dst);
        $finish;
      end
    endmodule
  )sv";
  auto design = frontend::CompileString("cyclic_force.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel kernel(*design);
  auto r = kernel.Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_EQ(r->stop_event.reason, StopReason::kFinished);
  EXPECT_EQ(r->stdout_text, "CYCLE_DONE\nPOST_CYCLE mid=3c dst=3c\n");
}

TEST(SvppDebugForceTest, HdlXmrDepositForceReleaseSlicesArraysAndBind) {
  constexpr const char* kSv = R"sv(
    module dut(input logic clk, input logic [7:0] port_in, output logic [7:0] port_out);
      logic [15:0] bus = 16'h1234;
      logic [7:0]  mem [0:3];
      logic [7:0]  direct_reg = 8'h11;
      logic [7:0]  drv = 8'h22;
      wire  [7:0]  w_sig;
      assign w_sig = drv;
      assign port_out = port_in;
      initial begin
        mem[0] = 8'h00;
        mem[1] = 8'h01;
        mem[2] = 8'h02;
        mem[3] = 8'h03;
      end
      always @(posedge clk) begin
        bus[7:0] <= 8'h56;
        mem[2]   <= 8'h99;
      end
    endmodule

    module dut_bind_probe(input logic clk);
      initial begin
        #3;
        // Relative path resolved against bound parent scope + force on DUT input port.
        $hdl_xmr_force("port_in", 8'hE7);
        #4;
        $hdl_xmr_release("port_in");
      end
    endmodule

    bind dut dut_bind_probe u_probe(.clk(clk));

    module top;
      logic clk = 1'b0;
      logic [7:0] top_in = 8'h33;
      logic [7:0] top_out;
      always #5 clk = ~clk;

      dut u_dut(.clk(clk), .port_in(top_in), .port_out(top_out));

      initial begin
        #1;
        // Deposit onto bit slice and unpacked array element via string paths.
        $hdl_xmr_deposit("top.u_dut.bus[15:8]", 8'hAB);
        $hdl_xmr_deposit("top.u_dut.mem[2]", 8'h44);
        $hdl_xmr_deposit(u_dut.direct_reg, 8'h77);
        #1;
        $display("D1 bus=%04h mem2=%02h dir=%02h", u_dut.bus, u_dut.mem[2], u_dut.direct_reg);

        // Force slice [15:8], array element mem[2], and wire w_sig across a posedge clk at t=5.
        $hdl_xmr_force("top.u_dut.bus[15:8]", 8'hCD);
        $hdl_xmr_force("top.u_dut.mem[2]", 8'hAA);
        $hdl_xmr_force("top.u_dut.w_sig", 8'hFF);
        #2;  // t=4: bind module has forced dut.port_in to 8'hE7
        $display("B1 port_out=%02h top_in=%02h", top_out, top_in);
        #2;  // t=6: posedge clk ran; bus[7:0]=56, bus[15:8] stays CD, mem[2] stays AA
        $display("F1 bus=%04h mem2=%02h w=%02h", u_dut.bus, u_dut.mem[2], u_dut.w_sig);

        // Release all forces; normal drivers resume (bus[15:8]=AB, mem[2]=99, w_sig=22).
        $hdl_xmr_release("top.u_dut.bus[15:8]");
        $hdl_xmr_release("top.u_dut.mem[2]");
        $hdl_xmr_release("top.u_dut.w_sig");
        #2;  // t=8: bind module also released port_in -> port_out back to 33
        $display("R1 bus=%04h mem2=%02h w=%02h port_out=%02h",
                 u_dut.bus, u_dut.mem[2], u_dut.w_sig, top_out);
        $finish;
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("hdl_xmr_ops.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto r = Kernel(*design).Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_NE(r->stdout_text.find("D1 bus=ab34 mem2=44 dir=77\n"), std::string::npos)
      << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("B1 port_out=e7 top_in=33\n"), std::string::npos)
      << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("F1 bus=cd56 mem2=aa w=ff\n"), std::string::npos)
      << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("R1 bus=ab56 mem2=99 w=22 port_out=33\n"), std::string::npos)
      << r->stdout_text;
}

TEST(SvppDebugForceTest, HdlXmrMirrorForceEventDrivenPropagationCycleGuardAndIrCache) {
  constexpr const char* kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic [7:0] src = 8'h10;
      logic [7:0] normal_drv = 8'hEE;
      wire  [7:0] dst;
      logic [7:0] dep_dst = 8'h00;
      logic [7:0] cyc_a = 8'h01;
      logic [7:0] cyc_b = 8'h02;
      assign dst = normal_drv;
      always #5 clk = ~clk;

      int cycle = 0;
      always @(posedge clk) begin
        cycle <= cycle + 1;
        if (cycle < 5) begin
          src <= 8'h20 + cycle[7:0];
        end
      end

      initial begin
        #1;
        $hdl_xmr_mirror_force("top.src", "top.dst");
        $hdl_xmr_mirror("top.src", "top.dep_dst");
        $display("M0 src=%02h dst=%02h dep=%02h", src, dst, dep_dst);

        repeat (5) begin
          @(posedge clk);
          #1;
          $display("MT t=%0t src=%02h dst=%02h dep=%02h", $time, src, dst, dep_dst);
        end

        // Release mirror_force -> dst immediately restores continuous driver 8'hEE.
        $hdl_xmr_release("top.dst");
        $hdl_xmr_release("top.dep_dst");
        #1;
        src = 8'h77;
        #1;
        $display("MREL src=%02h dst=%02h dep=%02h", src, dst, dep_dst);

        // Cyclic mirror safety: mirror(a, b) + mirror(b, a) must not infinite-loop.
        $hdl_xmr_mirror("top.cyc_a", "top.cyc_b");
        $hdl_xmr_mirror("top.cyc_b", "top.cyc_a");
        cyc_a = 8'h5A;
        #1;
        $display("MCYC a=%02h b=%02h", cyc_a, cyc_b);
        $hdl_xmr_release("top.cyc_a");
        $hdl_xmr_release("top.cyc_b");
        $finish;
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("hdl_xmr_mirror.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto r_orig = Kernel(*design).Run();
  ASSERT_TRUE(r_orig.has_value()) << r_orig.error().Format();
  EXPECT_NE(r_orig->stdout_text.find("M0 src=10 dst=10 dep=10\n"), std::string::npos)
      << r_orig->stdout_text;
  EXPECT_NE(r_orig->stdout_text.find("MT t=6 src=20 dst=20 dep=20\n"), std::string::npos)
      << r_orig->stdout_text;
  EXPECT_NE(r_orig->stdout_text.find("MT t=16 src=21 dst=21 dep=21\n"), std::string::npos)
      << r_orig->stdout_text;
  EXPECT_NE(r_orig->stdout_text.find("MT t=26 src=22 dst=22 dep=22\n"), std::string::npos)
      << r_orig->stdout_text;
  EXPECT_NE(r_orig->stdout_text.find("MT t=36 src=23 dst=23 dep=23\n"), std::string::npos)
      << r_orig->stdout_text;
  EXPECT_NE(r_orig->stdout_text.find("MT t=46 src=24 dst=24 dep=24\n"), std::string::npos)
      << r_orig->stdout_text;
  EXPECT_NE(r_orig->stdout_text.find("MREL src=77 dst=ee dep=24\n"), std::string::npos)
      << r_orig->stdout_text;
  EXPECT_NE(r_orig->stdout_text.find("MCYC a=5a b=5a\n"), std::string::npos)
      << r_orig->stdout_text;

  // Verify lossless `.ircache` round-trip produces identical execution results.
  const auto cache_path = std::filesystem::temp_directory_path() / "svpp_hdl_xmr_mirror.ircache";
  std::filesystem::remove(cache_path);
  auto saved = SaveSimDesignCache(*design, cache_path, "hdl_xmr_mirror_fp");
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();
  auto loaded = LoadSimDesignCache(cache_path, "hdl_xmr_mirror_fp");
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  auto r_cached = Kernel(*loaded).Run();
  ASSERT_TRUE(r_cached.has_value()) << r_cached.error().Format();
  EXPECT_EQ(r_cached->stdout_text, r_orig->stdout_text);
  std::filesystem::remove(cache_path);
}

TEST(SvppDebugForceTest, WaveformDumpTaskAliasesRouteToValidVcdOutput) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_dump_alias_test";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto req_fsdb = dir / "wave_out.fsdb";
  const auto out_vcd = dir / "wave_out.vcd";

  const std::string sv =
      "module top;\n"
      "  logic clk = 1'b0;\n"
      "  logic [7:0] cnt = 8'h00;\n"
      "  always #5 clk = ~clk;\n"
      "  always @(posedge clk) cnt <= cnt + 8'd1;\n"
      "  initial begin\n"
      "    $fsdbDumpfile(\"" +
      req_fsdb.string() +
      "\");\n"
      "    $fsdbDumpvars(0, top);\n"
      "    #12;\n"
      "    $fsdbDumpoff;\n"
      "    #10;\n"
      "    $fsdbDumpon;\n"
      "    $dumpall;\n"
      "    #10;\n"
      "    $fsdbDumpflush;\n"
      "    $finish;\n"
      "  end\n"
      "endmodule\n";

  auto design = frontend::CompileString("dump_alias.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto r = Kernel(*design).Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  ASSERT_TRUE(std::filesystem::exists(out_vcd)) << "Expected VCD fallback at " << out_vcd;
  EXPECT_GT(std::filesystem::file_size(out_vcd), 0u);

  std::ifstream ifs(out_vcd);
  std::ostringstream ss;
  ss << ifs.rdbuf();
  const std::string text = ss.str();
  EXPECT_NE(text.find("$enddefinitions $end"), std::string::npos);
  EXPECT_NE(text.find("$dumpvars"), std::string::npos);
  EXPECT_NE(text.find("$dumpoff"), std::string::npos);
  EXPECT_NE(text.find("$dumpon"), std::string::npos);
  EXPECT_NE(text.find("$dumpall"), std::string::npos);

  std::filesystem::remove_all(dir);
}

TEST(SvppDebugForceTest, HdlXmrMirrorSurvivesDynamicEventWaiterWakeup) {
  constexpr const char* kSv = R"sv(
    module top;
      logic [7:0] src = 8'd0;
      logic [7:0] dst = 8'd0;

      initial begin
        #1;
        $hdl_xmr_mirror("top.src", "top.dst");
        #2;
        src = 8'd1;
        #2;
        $display("S1 src=%0d dst=%0d", src, dst);
        src = 8'd2;
        #2;
        $display("S2 src=%0d dst=%0d", src, dst);
        src = 8'd3;
        #2;
        $display("S3 src=%0d dst=%0d", src, dst);
        $finish;
      end

      // One-shot dynamic waiter on `top.src`: when this waiter wakes at `src = 1`,
      // `dynamic_waiters[src]` becomes empty; the active mirror must keep its hook bit set!
      initial begin
        @(src);
        $display("WAITER_WOKE src=%0d", src);
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("hdl_xmr_mirror_waiter.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto r = Kernel(*design).Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_NE(r->stdout_text.find("WAITER_WOKE src=1\n"), std::string::npos) << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("S1 src=1 dst=1\n"), std::string::npos) << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("S2 src=2 dst=2\n"), std::string::npos) << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("S3 src=3 dst=3\n"), std::string::npos) << r->stdout_text;
}

TEST(SvppDebugForceTest, HdlXmrMirrorClearedOnRestoreSnapshotAndLoadCheckpoint) {
  constexpr const char* kSv = R"sv(
    module top;
      logic [7:0] src = 8'h11;
      logic [7:0] dst = 8'h00;
      logic       do_mirror = 1'b1;

      initial begin
        #5;
        if (do_mirror) begin
          $hdl_xmr_mirror("top.src", "top.dst");
        end
        #5;
        src = 8'h42;
        #5;
        $finish;
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("hdl_xmr_mirror_restore.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const auto sid_dst = design->FindSignal("top.dst");
  const auto sid_src = design->FindSignal("top.src");
  ASSERT_TRUE(sid_dst.has_value());
  ASSERT_TRUE(sid_src.has_value());

  const auto ckpt_path = std::filesystem::temp_directory_path() / "svpp_hdl_xmr_mirror.ckpt";
  std::filesystem::remove(ckpt_path);

  // 1. RestoreSnapshot clears post-snapshot mirrors.
  {
    Kernel kernel(*design);
    ASSERT_TRUE(kernel.RunUntil(2).has_value());
    EXPECT_EQ(kernel.State().ReadEffective(*sid_dst)->ToU64(), 0x00u);
    const KernelSnapshot snap = kernel.CaptureSnapshot();
    ASSERT_TRUE(kernel.SaveCheckpoint(ckpt_path).has_value());

    // Advance past t=5 so the mirror activates (`dst` becomes `0x11`).
    ASSERT_TRUE(kernel.RunUntil(8).has_value());
    EXPECT_EQ(kernel.State().ReadEffective(*sid_dst)->ToU64(), 0x11u);

    // Restore pre-mirror snapshot, disable future mirror install, and advance through `src = 0x42`.
    kernel.RestoreSnapshot(snap);
    EXPECT_EQ(kernel.State().ReadEffective(*sid_dst)->ToU64(), 0x00u);
    ASSERT_TRUE(kernel.DepositSignal("top.do_mirror", Logic4::Zero(1, false)).has_value());
    ASSERT_TRUE(kernel.Run().has_value());
    EXPECT_EQ(kernel.State().ReadEffective(*sid_src)->ToU64(), 0x42u);
    EXPECT_EQ(kernel.State().ReadEffective(*sid_dst)->ToU64(), 0x00u);
  }

  // 2. LoadCheckpoint clears post-checkpoint mirrors on an already-running kernel.
  {
    Kernel kernel(*design);
    ASSERT_TRUE(kernel.RunUntil(8).has_value());
    EXPECT_EQ(kernel.State().ReadEffective(*sid_dst)->ToU64(), 0x11u);

    ASSERT_TRUE(kernel.LoadCheckpoint(ckpt_path).has_value());
    EXPECT_EQ(kernel.State().ReadEffective(*sid_dst)->ToU64(), 0x00u);
    ASSERT_TRUE(kernel.DepositSignal("top.do_mirror", Logic4::Zero(1, false)).has_value());
    ASSERT_TRUE(kernel.Run().has_value());
    EXPECT_EQ(kernel.State().ReadEffective(*sid_src)->ToU64(), 0x42u);
    EXPECT_EQ(kernel.State().ReadEffective(*sid_dst)->ToU64(), 0x00u);
  }

  std::filesystem::remove(ckpt_path);
}

TEST(SvppDebugForceTest, HdlXmrMirrorForceSwitchToDepositAndPartialSliceRelease) {
  constexpr const char* kSv = R"sv(
    module top;
      logic [7:0] a = 8'h11;
      logic [7:0] b = 8'h22;
      logic [7:0] dst = 8'h00;
      logic [7:0] dst2 = 8'h00;

      initial begin
        #1;
        // 1. Switch `$hdl_xmr_mirror_force("top.a", "top.dst")` -> `$hdl_xmr_mirror("top.b", "top.dst")`.
        $hdl_xmr_mirror_force("top.a", "top.dst");
        #1;
        $display("MF1 dst=%02h", dst);
        $hdl_xmr_mirror("top.b", "top.dst");
        #1;
        $display("MD1 dst=%02h", dst);
        a = 8'h99;
        b = 8'h55;
        #1;
        $display("MD2 dst=%02h", dst);
        b = 8'h7A;
        #1;
        $display("MD3 dst=%02h", dst);

        // 2. Partial slice release of a `[7:0]` force-mirror releases the full force-mirror mask.
        $hdl_xmr_mirror_force("top.a", "top.dst2[7:0]");
        #1;
        $display("PF1 dst2=%02h", dst2);
        $hdl_xmr_release("top.dst2[3:0]");
        #1;
        dst2 = 8'hC3;
        #1;
        $display("PF2 dst2=%02h", dst2);
        $finish;
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("hdl_xmr_mirror_switch.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto r = Kernel(*design).Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_NE(r->stdout_text.find("MF1 dst=11\n"), std::string::npos) << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("MD1 dst=22\n"), std::string::npos) << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("MD2 dst=55\n"), std::string::npos) << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("MD3 dst=7a\n"), std::string::npos) << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("PF1 dst2=99\n"), std::string::npos) << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("PF2 dst2=c3\n"), std::string::npos) << r->stdout_text;
}

TEST(SvppDebugForceTest, HdlXmrSupportsStringLocalparamsParametersAndImportedPackageStrings) {
  constexpr const char* kSv = R"sv(
    package xmr_paths_pkg;
      string pkg_var_target = "top.u_dut.r";
      localparam string PKG_PARAM_TARGET = "top.u_dut.s";
    endpackage

    module dut;
      logic [7:0] q = 8'h00;
      logic [7:0] p = 8'h00;
      logic [7:0] r = 8'h00;
      logic [7:0] s = 8'h00;
    endmodule

    module top #(
      parameter string PARAM_TARGET = "top.u_dut.p"
    );
      import xmr_paths_pkg::*;
      localparam string TARGET = "top.u_dut.q";

      dut u_dut();

      initial begin
        #1;
        $hdl_xmr_force(TARGET, 8'h5A);
        $hdl_xmr_force(PARAM_TARGET, 8'hA5);
        $hdl_xmr_force(pkg_var_target, 8'h3C);
        $hdl_xmr_force(PKG_PARAM_TARGET, 8'hC3);
        #1;
        $display("FORCED q=%02h p=%02h r=%02h s=%02h", u_dut.q, u_dut.p, u_dut.r, u_dut.s);
        $hdl_xmr_release(TARGET);
        $hdl_xmr_release(PARAM_TARGET);
        $hdl_xmr_release(pkg_var_target);
        $hdl_xmr_release(PKG_PARAM_TARGET);
        #1;
        $display("RELEASED q=%02h p=%02h r=%02h s=%02h", u_dut.q, u_dut.p, u_dut.r, u_dut.s);
        $finish;
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("hdl_xmr_str_params.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto r = Kernel(*design).Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_NE(r->stdout_text.find("FORCED q=5a p=a5 r=3c s=c3\n"), std::string::npos)
      << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("RELEASED q=00 p=00 r=00 s=00\n"), std::string::npos)
      << r->stdout_text;
}

TEST(SvppDebugForceTest, XmForceReleaseDepositAndMirrorAliases) {
  constexpr const char* kSv = R"sv(
    module dut(
      input  logic       clk,
      input  logic [7:0] port_in,
      output logic [7:0] port_out
    );
      logic [15:0] bus = 16'h1234;
      logic [7:0]  mem [0:3];
      wire  [7:0]  w_sig;
      assign w_sig = 8'h22;
      assign port_out = port_in;

      always @(posedge clk) begin
        bus[7:0] <= 8'h56;
        mem[2]   <= 8'h99;
      end
    endmodule

    module top;
      logic clk = 1'b0;
      logic [7:0] top_in = 8'h33;
      logic [7:0] top_out;
      logic [7:0] src = 8'h10;
      logic [7:0] mir_dst = 8'h00;
      wire  [7:0] mir_force_dst;
      assign mir_force_dst = 8'hEE;
      always #5 clk = ~clk;

      dut u_dut(.clk(clk), .port_in(top_in), .port_out(top_out));

      initial begin
        #1;
        // Deposit with both quoted SV literal string and numeric expression.
        $xm_deposit("top.u_dut.bus[15:8]", "8'hAB");
        $xm_deposit("top.u_dut.mem[2]", 8'h44);
        #1;
        $display("XD1 bus=%04h mem2=%02h", u_dut.bus, u_dut.mem[2]);

        // Force bit-slice, array element, wire, and DUT input port (must not be port-collapsed).
        $xm_force("top.u_dut.bus[15:8]", "8'hCD");
        $xm_force("top.u_dut.mem[2]", 8'hAA);
        $xm_force("top.u_dut.w_sig", "8'hFF");
        $xm_force("top.u_dut.port_in", "8'hE7");
        #2;
        $display("XB1 port_out=%02h top_in=%02h", top_out, top_in);
        #2;  // posedge clk at t=5 ran
        $display("XF1 bus=%04h mem2=%02h w=%02h", u_dut.bus, u_dut.mem[2], u_dut.w_sig);

        // Release all forces.
        $xm_release("top.u_dut.bus[15:8]");
        $xm_release("top.u_dut.mem[2]");
        $xm_release("top.u_dut.w_sig");
        $xm_release("top.u_dut.port_in");
        #1;
        $display("XR1 bus=%04h mem2=%02h w=%02h port_out=%02h",
                 u_dut.bus, u_dut.mem[2], u_dut.w_sig, top_out);

        // `$xm_mirror(dst, src)` and `$xm_mirror_force(dst, src)` destination-first convention.
        $xm_mirror("top.mir_dst", "top.src");
        $xm_mirror_force("top.mir_force_dst", "top.src");
        $display("XM0 src=%02h dst=%02h fdst=%02h", src, mir_dst, mir_force_dst);
        src = 8'h7A;
        #1;
        $display("XM1 src=%02h dst=%02h fdst=%02h", src, mir_dst, mir_force_dst);
        $xm_release("top.mir_dst");
        $xm_release("top.mir_force_dst");
        #1;
        src = 8'h91;
        #1;
        $display("XM2 src=%02h dst=%02h fdst=%02h", src, mir_dst, mir_force_dst);
        $finish;
      end
    endmodule
  )sv";

  auto design = frontend::CompileString("xm_force_aliases.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto r = Kernel(*design).Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_NE(r->stdout_text.find("XD1 bus=ab34 mem2=44\n"), std::string::npos) << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("XB1 port_out=e7 top_in=33\n"), std::string::npos)
      << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("XF1 bus=cd56 mem2=aa w=ff\n"), std::string::npos)
      << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("XR1 bus=ab56 mem2=99 w=22 port_out=33\n"), std::string::npos)
      << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("XM0 src=10 dst=10 fdst=10\n"), std::string::npos)
      << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("XM1 src=7a dst=7a fdst=7a\n"), std::string::npos)
      << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("XM2 src=91 dst=7a fdst=ee\n"), std::string::npos)
      << r->stdout_text;
}

}  // namespace
