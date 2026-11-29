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
    design.signal_by_path.emplace(s.full_path, id);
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

}  // namespace
