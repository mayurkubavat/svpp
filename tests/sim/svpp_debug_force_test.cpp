#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/debug_control.hpp"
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

}  // namespace
