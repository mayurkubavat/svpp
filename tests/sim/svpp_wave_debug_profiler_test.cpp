/// @file svpp_wave_debug_profiler_test.cpp
/// @brief Verification suite for Scalable Waveform Dumping (VCD/FST/$dump*/Arrays/Transactions),
///        Interactive X-Origin/Driver-Load/Breakpoint/Hung-Process Debug, and
///        CPU/Constraint/Heap Simulation Profiling (3 subsystems x 4 regimes = 12 corners).

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "svpp/frontend/ip_protect.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sc/cosim.hpp"
#include "svpp/sim/debug_control.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/profiler_debug.hpp"
#include "svpp/wavedb/fst.hpp"
#include "svpp/wavedb/wavedb.hpp"

#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

namespace {

using namespace svpp;

std::string ReadWholeFile(const std::filesystem::path& p) {
  std::ifstream ifs(p, std::ios::binary);
  std::ostringstream ss;
  ss << ifs.rdbuf();
  return ss.str();
}

std::filesystem::path MakeTempDir(std::string_view tag) {
  auto dir = std::filesystem::temp_directory_path() / ("svpp_" + std::string(tag));
  std::filesystem::create_directories(dir);
  return dir;
}

class CosimTestAdapter final : public sc::ScModelAdapter {
 public:
  std::unordered_map<std::string, Logic4> in_ports;
  std::unordered_map<std::string, Logic4> out_ports;
  std::function<void(uint64_t, CosimTestAdapter&)> on_settle;

  void WritePort(std::string_view p, const Logic4& v) override { in_ports[std::string(p)] = v; }
  void AdvanceTo(uint64_t) override {}
  void SettleDeltas(uint64_t t) override {
    if (on_settle) {
      on_settle(t, *this);
    }
  }
  std::optional<Logic4> ReadPort(std::string_view p) const override {
    auto it = out_ports.find(std::string(p));
    return (it != out_ports.end()) ? std::optional<Logic4>(it->second) : std::nullopt;
  }
};

// =============================================================================
// Subsystem 6: wave_dumpvars_limit_fst (4 regimes)
// =============================================================================

TEST(SvppWaveDebugProfilerTest, WaveDumpvarsLimitFst_FunctionalBaseline) {
  const auto tmp = MakeTempDir("wave_base");
  const auto vcd_p = tmp / "scoped.vcd";
  const auto fst_p = tmp / "scoped.fst";

  const std::string sv = R"sv(
module leaf;
  logic [7:0] deep_sig = 8'h11;
  initial begin #5 deep_sig = 8'h22; end
endmodule
module mid;
  logic [7:0] mid_sig = 8'h01;
  leaf u_leaf();
  initial begin #5 mid_sig = 8'h02; #10 mid_sig = 8'h03; #10 mid_sig = 8'h04; end
endmodule
module top;
  logic [7:0] top_sig = 8'hAA;
  logic [7:0] grid[0:1][0:1];
  mid u_mid();
  longint tr1;
  initial begin
    $dumpfile("scoped.vcd");
    $dumpvars(1, top.u_mid);
    $dumpvars(1, top.grid);
    grid[0][1] = 8'h55;
    tr1 = $svpp_tr_begin("axi_bus", "WRITE_BURST");
    #5 top_sig = 8'hBB; grid[1][0] = 8'h77;
    $dumpoff;
    #10 top_sig = 8'hCC;
    $dumpon;
    #10 grid[0][1] = 8'h99;
    $svpp_tr_end(tr1, "ok");
    $dumpflush;
    #5 $finish;
  end
endmodule
)sv";

  auto design = frontend::CompileString("wave_tasks.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  sim::RunOptions ropts;
  ropts.work_dir = tmp;
  sim::Kernel kernel(*design, ropts);

  wavedb::WaveDb wdb;
  wavedb::WaveDbRecorder wrec(wdb, *design);
  wavedb::FstWriter fst_w;
  wavedb::FstDumpFilter flt;
  flt.depth = 1;
  flt.scope = "top.u_mid";
  flt.extra_scopes = {{1, "top.grid[0][1]"}, {1, "top.grid[1][0]"}};
  ASSERT_TRUE(fst_w.Open(fst_p, *design, flt).has_value());
  wavedb::FstRecorder frec(fst_w, *design, &wrec);
  wrec.CaptureInitial(kernel.State());
  frec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&frec);

  auto rr = kernel.Run();
  ASSERT_TRUE(rr.has_value()) << rr.error().Format();
  ASSERT_TRUE(fst_w.Close().has_value());

  // Check VCD depth=1 filtering, $dumpoff/$dumpon markers, and 2D array capture.
  const std::string vcd_txt = ReadWholeFile(vcd_p);
  EXPECT_NE(vcd_txt.find("mid_sig"), std::string::npos);
  EXPECT_EQ(vcd_txt.find("deep_sig"), std::string::npos);
  EXPECT_NE(vcd_txt.find("grid[0][1]"), std::string::npos);
  EXPECT_NE(vcd_txt.find("$dumpoff"), std::string::npos);
  EXPECT_NE(vcd_txt.find("$dumpon"), std::string::npos);

  // Check FST reload preserves depth=1 filtering & 2D array values.
  auto loaded = wavedb::WaveDb::LoadFst(fst_p);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_TRUE(loaded->FindSignal("top.u_mid.mid_sig").has_value());
  EXPECT_FALSE(loaded->FindSignal("top.u_mid.u_leaf.deep_sig").has_value());
  const auto g01 = loaded->ValueAtPath("top.grid[0][1]", 25);
  ASSERT_TRUE(g01.has_value());
  EXPECT_EQ(g01->value.ToU64(), 0x99u);

  // Check transaction stream capture in WaveDb.
  ASSERT_EQ(wdb.Transactions().size(), 1u);
  EXPECT_EQ(wdb.Transactions()[0].stream, "axi_bus");
  EXPECT_EQ(wdb.Transactions()[0].label, "WRITE_BURST");
  EXPECT_EQ(wdb.Transactions()[0].start_time, 0u);
  EXPECT_EQ(wdb.Transactions()[0].end_time, 25u);
  EXPECT_FALSE(wdb.Transactions()[0].active);
  EXPECT_EQ(wdb.TransactionsInWindow("axi_*", 10, 20).size(), 1u);
  EXPECT_NE(wdb.TransactionsToJson().find("WRITE_BURST"), std::string::npos);
}

TEST(SvppWaveDebugProfilerTest, WaveDumpvarsLimitFst_HighFanoutScale) {
  std::string sv = "module top;\n  logic clk = 0;\n  always #2 clk = ~clk;\n";
  for (int i = 0; i < 32; ++i) {
    sv += "  logic [31:0] r" + std::to_string(i) + " = 32'd" + std::to_string(i) + ";\n";
    sv += "  always @(posedge clk) r" + std::to_string(i) + " <= r" + std::to_string(i) +
          " + 32'h1357;\n";
  }
  sv += "  initial begin #200; $finish; end\nendmodule\n";
  auto design = frontend::CompileString("fst_stream_scale.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto fst_p = MakeTempDir("wave_scale") / "stream_scale.fst";
  sim::Kernel kernel(*design);
  wavedb::FstWriter fst_w;
  wavedb::FstDumpFilter flt;
  flt.vc_block_max_bytes = 512;  // Force frequent bounded-memory streaming flushes.
  ASSERT_TRUE(fst_w.Open(fst_p, *design, flt).has_value());
  wavedb::FstRecorder frec(fst_w, *design);
  frec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&frec);

  ASSERT_TRUE(kernel.Run().has_value());
  ASSERT_TRUE(fst_w.Close().has_value());
  EXPECT_GT(fst_w.FlushedBlockCount(), 2u);

  auto loaded = wavedb::WaveDb::LoadFst(fst_p);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_GE(loaded->Signals().size(), 33u);
  const auto r31_end = loaded->ValueAtPath("top.r31", 200);
  ASSERT_TRUE(r31_end.has_value());
  EXPECT_EQ(r31_end->value, *kernel.State().ReadEffective(*design->FindSignal("top.r31")));
}

TEST(SvppWaveDebugProfilerTest, WaveDumpvarsLimitFst_ErrorIsolationSecurity) {
  const auto tmp = MakeTempDir("wave_limit");
  const auto vcd_p = tmp / "capped.vcd";
  const auto fst_p = tmp / "capped.fst";

  const std::string sv = R"sv(
module top;
  logic [31:0] cnt = 0;
  initial begin
    $dumpfile("capped.vcd");
    $dumplimit(512);
    $dumpvars(0, top);
    for (int i = 0; i < 200; i = i + 1) begin
      #1 cnt = cnt + 32'h10101;
    end
    $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("dumplimit.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  sim::RunOptions ropts;
  ropts.work_dir = tmp;
  sim::Kernel kernel(*design, ropts);
  wavedb::FstWriter fst_w;
  wavedb::FstDumpFilter flt;
  flt.vc_block_max_bytes = 128;
  flt.dump_limit_bytes = 600;
  ASSERT_TRUE(fst_w.Open(fst_p, *design, flt).has_value());
  wavedb::FstRecorder frec(fst_w, *design);
  frec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&frec);

  auto rr = kernel.Run();
  ASSERT_TRUE(rr.has_value()) << rr.error().Format();
  ASSERT_TRUE(fst_w.Close().has_value());

  // Both VCD and FST hit their byte cap cleanly without crash or corruption!
  EXPECT_TRUE(kernel.DumpHitLimit());
  EXPECT_LE(std::filesystem::file_size(vcd_p), 512u);
  EXPECT_TRUE(fst_w.HitDumpLimit());

  // Even after hitting $dumplimit, the FST file remains valid and parseable by LoadFst!
  auto loaded = wavedb::WaveDb::LoadFst(fst_p);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_TRUE(loaded->FindSignal("top.cnt").has_value());
}

TEST(SvppWaveDebugProfilerTest, WaveDumpvarsLimitFst_MultiDomainCosim) {
  const std::string sv = R"sv(
module top;
  logic [7:0] a = 8'd1;
  real v = 1.0;
  logic [7:0] tbl[0:1][0:1];
  initial begin
    tbl[0][0] = 8'hA0;
    #5 a = 8'd2; v = 3.5; tbl[1][1] = 8'hB1;
    #5 $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("wave_multidomain.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto fst_p = MakeTempDir("wave_cosim") / "multi.fst";
  sim::Kernel kernel(*design);
  wavedb::WaveDb wdb;
  wavedb::WaveDbRecorder wrec(wdb, *design);
  wavedb::FstWriter fst_w;
  ASSERT_TRUE(fst_w.Open(fst_p, *design).has_value());
  wavedb::FstRecorder frec(fst_w, *design, &wrec);
  wrec.CaptureInitial(kernel.State());
  frec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&frec);

  const uint64_t tid = kernel.BeginTransaction("rnm_link", "DAC_SETTLE", 0, {{"unit", "mV"}});
  ASSERT_TRUE(kernel.RunUntil(6).has_value());
  kernel.EndTransaction(tid, "settled");
  ASSERT_TRUE(kernel.Run().has_value());
  ASSERT_TRUE(fst_w.Close().has_value());

  EXPECT_EQ(wdb.Transactions().size(), 1u);
  EXPECT_EQ(wdb.Transactions()[0].status, "settled");
  auto loaded = wavedb::WaveDb::LoadFst(fst_p);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(loaded->ValueAtPath("top.tbl[1][1]", 10)->value.ToU64(), 0xB1u);
}

// =============================================================================
// Subsystem 7: debug_xorigin_breakpoints (4 regimes)
// =============================================================================

TEST(SvppWaveDebugProfilerTest, DebugXOriginBreakpoints_FunctionalBaseline) {
  const std::string sv = R"sv(
module top;
  logic [7:0] src_x = 8'h00;
  logic [7:0] mid_val;
  logic [7:0] final_out;
  logic [7:0] counter = 8'd0;
  assign mid_val = src_x + 8'd1;
  assign final_out = mid_val ^ 8'h0F;
  initial begin
    #5 counter = 8'd3;
    #5 counter = 8'd12;
    #5 src_x = 8'b1010_xxxx;
    #5 counter = 8'd20;
    #5 $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("xorigin_bp.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  sim::Kernel kernel(*design);
  wavedb::WaveDb wdb;
  wavedb::WaveDbRecorder wrec(wdb, *design);
  wrec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&wrec);

  // Conditional watchpoint: break when `counter > 10`.
  auto wp_gt = kernel.Debugger().AddConditionalWatchpoint(
      *design, "top.counter", sim::WatchPredicateKind::kGreaterThan, Logic4::FromU64(8, 10));
  ASSERT_TRUE(wp_gt.has_value());
  // Conditional watchpoint: break when `final_out` becomes X.
  auto wp_x = kernel.Debugger().AddConditionalWatchpoint(*design, "top.final_out",
                                                         sim::WatchPredicateKind::kHasX);
  ASSERT_TRUE(wp_x.has_value());

  auto r1 = kernel.Run();
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->stop_event.reason, sim::StopReason::kWatchpoint);
  EXPECT_EQ(r1->stop_event.breakpoint_id, *wp_gt);
  EXPECT_EQ(r1->end_time, 10u);

  auto r2 = kernel.Run();
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2->stop_event.reason, sim::StopReason::kWatchpoint);
  EXPECT_EQ(r2->stop_event.breakpoint_id, *wp_x);
  EXPECT_EQ(r2->end_time, 15u);

  // Causal X-origin trace with upstream drivers AND downstream loads!
  const auto xpkt = wdb.FindXOrigin("top.final_out", 15);
  ASSERT_TRUE(xpkt.x_origin_signal.has_value());
  EXPECT_EQ(*xpkt.x_origin_signal, "top.src_x");
  EXPECT_EQ(*xpkt.x_origin_time, 15u);
  const auto conn = kernel.TraceSignalDriversAndLoads("top.mid_val");
  EXPECT_FALSE(conn.drivers.empty());
  EXPECT_FALSE(conn.loads.empty());

  // Hung-process + UVM objection call-stack introspection!
  const std::string sv_hung = R"sv(
class my_uvm_objection;
  string m_name;
  int m_total_count;
  function new(string n);
    m_name = n;
    m_total_count = 1;
  endfunction
endclass
module top;
  semaphore sem;
  event never_ev;
  my_uvm_objection obj;
  task automatic inner_wait();
    sem.get(1);
  endtask
  task automatic outer_seq();
    inner_wait();
  endtask
  initial begin
    sem = new(0);
    obj = new("run_phase_objection");
    fork
      outer_seq();
      @(never_ev);
    join
  end
endmodule
)sv";
  auto d_hung = frontend::CompileString("hung_proc.sv", sv_hung);
  ASSERT_TRUE(d_hung.has_value()) << d_hung.error().Format();
  sim::Kernel kh(*d_hung);
  auto rh = kh.RunUntil(10);
  ASSERT_TRUE(rh.has_value()) << rh.error().Format();

  const auto hrep = kh.InspectHungProcesses();
  EXPECT_GE(hrep.hung_processes.size(), 2u);
  bool found_sem_stack = false;
  for (const auto& p : hrep.hung_processes) {
    if (p.wait_reason.contains("semaphore")) {
      for (const auto& fr : p.stack_frames) {
        if (fr.name.contains("inner_wait") || fr.name.contains("outer_seq")) {
          found_sem_stack = true;
        }
      }
    }
  }
  EXPECT_TRUE(found_sem_stack) << hrep.ToText();
  ASSERT_EQ(hrep.active_objections.size(), 1u);
  EXPECT_EQ(hrep.active_objections[0].name, "run_phase_objection");
  EXPECT_EQ(hrep.active_objections[0].raised_count, 1);
  EXPECT_NE(hrep.ToJson().find("run_phase_objection"), std::string::npos);
}

TEST(SvppWaveDebugProfilerTest, DebugXOriginBreakpoints_HighFanoutScale) {
  std::string sv = "module top;\n  logic [7:0] s0 = 8'd0;\n";
  for (int i = 1; i <= 10; ++i) {
    sv += "  logic [7:0] s" + std::to_string(i) + ";\n";
    sv += "  assign s" + std::to_string(i) + " = s" + std::to_string(i - 1) + " + 8'd1;\n";
  }
  sv += "  event ev_wait;\n  initial begin\n    #5 s0 = 8'hXX;\n    fork\n";
  for (int w = 0; w < 8; ++w) {
    sv += "      @(ev_wait);\n";
  }
  sv += "    join\n  end\nendmodule\n";

  auto design = frontend::CompileString("debug_scale.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  sim::Kernel kernel(*design);
  wavedb::WaveDb wdb;
  wavedb::WaveDbRecorder wrec(wdb, *design);
  wrec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&wrec);

  ASSERT_TRUE(kernel.RunUntil(10).has_value());
  const auto xpkt = wdb.FindXOrigin("top.s10", 10, 16);
  ASSERT_TRUE(xpkt.x_origin_signal.has_value());
  EXPECT_EQ(*xpkt.x_origin_signal, "top.s0");
  EXPECT_EQ(*xpkt.x_origin_time, 5u);

  const auto hrep = kernel.InspectHungProcesses();
  EXPECT_GE(hrep.hung_processes.size(), 8u);
}

TEST(SvppWaveDebugProfilerTest, DebugXOriginBreakpoints_ErrorIsolationSecurity) {
  const std::string sv = R"sv(
module top;
  logic [7:0] a = 8'd1;
  initial begin
    #5 a = 8'd2;
    #5 a = 8'd3;
    #5 $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("bp_err.sv", sv);
  ASSERT_TRUE(design.has_value());
  sim::Kernel kernel(*design);

  // Unknown watchpoint signal fails cleanly with kSignalNotFound.
  auto bad_wp = kernel.Debugger().AddWatchpoint(*design, "top.does_not_exist");
  EXPECT_FALSE(bad_wp.has_value());
  EXPECT_EQ(bad_wp.error().code, ErrorCode::kSignalNotFound);

  // Disabled watchpoint does not trigger; removing it cleanly detaches.
  auto wp = kernel.Debugger().AddWatchpoint(*design, "top.a", Logic4::FromU64(8, 2));
  ASSERT_TRUE(wp.has_value());
  EXPECT_TRUE(kernel.Debugger().SetEnabled(*wp, false));
  auto rr = kernel.Run();
  ASSERT_TRUE(rr.has_value());
  EXPECT_EQ(rr->stop_event.reason, sim::StopReason::kFinished);
  EXPECT_TRUE(kernel.Debugger().Remove(*wp));
}

TEST(SvppWaveDebugProfilerTest, DebugXOriginBreakpoints_MultiDomainCosim) {
  const std::string sv = R"sv(
module top;
  logic [7:0] src = 8'd1;
  logic [7:0] boundary_sig;
  assign boundary_sig = src;
  initial begin
    #5 src = 8'bxxxx_0001;
    #5 $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("xorigin_cosim.sv", sv);
  ASSERT_TRUE(design.has_value());

  CosimTestAdapter sc_dom;
  sc::CosimCoordinator coord(*design, sc_dom,
                             {{.sv_path = "top.boundary_sig",
                               .sc_port = "in",
                               .width = 8,
                               .sv_to_sc = true,
                               .sc_is_2state = true}},
                             sc::XGuardMode::kWarnAndCoerceZero);
  auto rep = coord.Run();
  ASSERT_TRUE(rep.has_value()) << rep.error().Format();
  EXPECT_FALSE(rep->x_violations.empty());
  const auto xpkt = rep->sv_wavedb.FindXOrigin("top.boundary_sig", 5);
  ASSERT_TRUE(xpkt.x_origin_signal.has_value());
  EXPECT_EQ(*xpkt.x_origin_signal, "top.src");
}

// =============================================================================
// Subsystem 8: prof_cpu_constraint_heap (4 regimes)
// =============================================================================

TEST(SvppWaveDebugProfilerTest, ProfCpuConstraintHeap_FunctionalBaseline) {
  const auto tmp = MakeTempDir("prof_base");
  const auto json_p = tmp / "profile.json";

  const std::string sv = R"sv(
class packet_item;
`ifdef USE_CRV
  rand bit [7:0] addr;
  rand bit [7:0] data;
  constraint c_addr { addr inside {[16:64]}; }
`else
  bit [7:0] addr;
  bit [7:0] data;
`endif
endclass
class scoreboard_entry;
  int tag;
  string label;
  function new(int t); tag = t; label = "entry"; endfunction
endclass
module worker(input logic clk);
  int acc = 0;
  always @(posedge clk) acc <= acc + 1;
endmodule
module top;
  logic clk = 0;
  always #5 clk = ~clk;
  worker u_w0(clk);
  worker u_w1(clk);
  packet_item pkts[$];
  scoreboard_entry ents[$];
  initial begin
    for (int i = 0; i < 8; i = i + 1) begin
      automatic packet_item p = new();
      automatic scoreboard_entry e = new(i);
`ifdef USE_CRV
      void'(p.randomize());
`endif
      pkts.push_back(p);
      ents.push_back(e);
    end
    #50 $finish;
  end
endmodule
)sv";

  frontend::CompileOptions copts;
#ifdef SVPP_HAS_CRAVE
  copts.defines["USE_CRV"] = "1";
  copts.features.enable_crv = true;
#endif
  auto design = frontend::CompileString("prof_base.sv", sv, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  sim::RunOptions ropts;
  ropts.plusargs = {"svpp_profile", "svpp_profile_json=" + json_p.string()};
  sim::Kernel kernel(*design, ropts);
#ifdef SVPP_HAS_CRAVE
  auto solver = crave_adapter::CreateCraveSolver({.seed = 12345u});
  kernel.SetConstraintSolver(solver.get());
#endif

  auto rr = kernel.Run();
  ASSERT_TRUE(rr.has_value()) << rr.error().Format();

  const sim::ProfileReport rep = kernel.CaptureProfileReport();
  EXPECT_TRUE(rep.enabled);
  EXPECT_GE(rep.modules.size(), 3u);
  EXPECT_GE(rep.processes.size(), 3u);
  EXPECT_GE(rep.total_live_objects, 16u);
  EXPECT_GT(rep.total_live_heap_bytes, 0u);
  EXPECT_GE(rep.heap_classes.size(), 2u);
#ifdef SVPP_HAS_CRAVE
  ASSERT_FALSE(rep.constraints.empty());
  EXPECT_EQ(rep.constraints[0].class_name, "packet_item");
  EXPECT_EQ(rep.constraints[0].call_count, 8u);
  EXPECT_EQ(rep.constraints[0].sat_count, 8u);
#endif

  // Verify JSON report was automatically exported by +svpp_profile_json=<path>.
  ASSERT_TRUE(std::filesystem::exists(json_p));
  const std::string jtxt = ReadWholeFile(json_p);
  EXPECT_NE(jtxt.find("\"svpp.profile/1\""), std::string::npos);
  EXPECT_NE(jtxt.find("packet_item"), std::string::npos);
  EXPECT_NE(jtxt.find("scoreboard_entry"), std::string::npos);
}

TEST(SvppWaveDebugProfilerTest, ProfCpuConstraintHeap_HighFanoutScale) {
  std::string sv = R"sv(
class tx_obj;
  int payload[4];
  function new(int k); payload[0] = k; endfunction
endclass
module lane(input logic clk, output logic [7:0] q);
  always @(posedge clk) q <= q + 8'd1;
endmodule
module top;
  logic clk = 0;
  always #1 clk = ~clk;
)sv";
  for (int i = 0; i < 16; ++i) {
    sv += "  wire [7:0] q" + std::to_string(i) + ";\n";
    sv += "  lane u" + std::to_string(i) + "(clk, q" + std::to_string(i) + ");\n";
  }
  sv += R"sv(
  tx_obj keep[$];
  initial begin
    for (int i = 0; i < 400; i = i + 1) begin
      automatic tx_obj t = new(i);
      if (i < 50) keep.push_back(t);
      t = null;
    end
    #40 $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("prof_scale.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  sim::RunOptions ropts;
  ropts.profile.enabled = true;
  ropts.hvl_gc_threshold = 64;
  sim::Kernel kernel(*design, ropts);
  ASSERT_TRUE(kernel.Run().has_value());
  (void)kernel.CollectGarbage();

  const auto rep = kernel.CaptureProfileReport();
  EXPECT_TRUE(rep.enabled);
  EXPECT_GE(rep.modules.size(), 17u);
  bool found_tx = false;
  for (const auto& hc : rep.heap_classes) {
    if (hc.class_name == "tx_obj") {
      found_tx = true;
      EXPECT_GE(hc.total_allocated, 400u);
      EXPECT_EQ(hc.live_objects, 50u);
    }
  }
  EXPECT_TRUE(found_tx);
}

TEST(SvppWaveDebugProfilerTest, ProfCpuConstraintHeap_ErrorIsolationSecurity) {
  const std::string sv = R"sv(
class impossible_item;
`ifdef USE_CRV
  rand bit [7:0] x;
  constraint c_bad { x > 200; x < 10; }
`else
  bit [7:0] x;
`endif
endclass
module top;
  int ok = 1;
  initial begin
    automatic impossible_item it = new();
`ifdef USE_CRV
    ok = it.randomize();
`endif
    #1 $finish;
  end
endmodule
)sv";
  frontend::CompileOptions copts;
#ifdef SVPP_HAS_CRAVE
  copts.defines["USE_CRV"] = "1";
  copts.features.enable_crv = true;
#endif
  auto design = frontend::CompileString("prof_err.sv", sv, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // 1. Profiler disabled by default -> zero timing records.
  {
    sim::Kernel k_off(*design);
#ifdef SVPP_HAS_CRAVE
    auto s1 = crave_adapter::CreateCraveSolver({.seed = 1u});
    k_off.SetConstraintSolver(s1.get());
#endif
    ASSERT_TRUE(k_off.Run().has_value());
    const auto rep = k_off.CaptureProfileReport();
    EXPECT_FALSE(rep.enabled);
    EXPECT_EQ(rep.total_profiled_ns, 0u);
  }

  // 2. Profiler enabled records UNSAT count cleanly and rejects invalid output path.
  {
    sim::RunOptions ropts;
    ropts.profile.enabled = true;
    sim::Kernel k_on(*design, ropts);
#ifdef SVPP_HAS_CRAVE
    auto s2 = crave_adapter::CreateCraveSolver({.seed = 1u});
    k_on.SetConstraintSolver(s2.get());
#endif
    ASSERT_TRUE(k_on.Run().has_value());
    const auto rep = k_on.CaptureProfileReport();
#ifdef SVPP_HAS_CRAVE
    ASSERT_EQ(rep.constraints.size(), 1u);
    EXPECT_EQ(rep.constraints[0].unsat_count, 1u);
    EXPECT_EQ(rep.constraints[0].sat_count, 0u);
#endif
    auto bad_w = rep.WriteJson("/nonexistent_svpp_dir_000/profile.json");
    EXPECT_FALSE(bad_w.has_value());
    EXPECT_EQ(bad_w.error().code, ErrorCode::kIo);
  }
}

TEST(SvppWaveDebugProfilerTest, ProfCpuConstraintHeap_MultiDomainCosim) {
  const auto json_p = MakeTempDir("prof_cosim") / "cosim_prof.json";
  const std::string sv = R"sv(
module top;
  logic [7:0] a = 8'd1;
  logic [7:0] b = 8'd0;
  initial begin
    #5 a = 8'd4;
    #5 a = 8'd9;
    #5 $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("prof_cosim.sv", sv);
  ASSERT_TRUE(design.has_value());

  CosimTestAdapter dom;
  dom.on_settle = [](uint64_t, CosimTestAdapter& self) {
    self.out_ports["b"] = Logic4::FromU64(8, self.in_ports["a"].ToU64().value_or(0) * 2u);
  };
  sc::CosimCoordinator coord(
      *design, dom,
      {
          {.sv_path = "top.a", .sc_port = "a", .width = 8, .sv_to_sc = true},
          {.sv_path = "top.b", .sc_port = "b", .width = 8, .sv_to_sc = false, .drive_sv = true},
      });
  sim::RunOptions ropts;
  ropts.plusargs = {"svpp_profile_json=" + json_p.string()};
  auto rep = coord.Run(ropts);
  ASSERT_TRUE(rep.has_value()) << rep.error().Format();
  EXPECT_TRUE(rep->equivalent);
  ASSERT_TRUE(std::filesystem::exists(json_p));
  const std::string jtxt = ReadWholeFile(json_p);
  EXPECT_NE(jtxt.find("\"svpp.profile/1\""), std::string::npos);
  EXPECT_NE(jtxt.find("\"top\""), std::string::npos);
}

}  // namespace
