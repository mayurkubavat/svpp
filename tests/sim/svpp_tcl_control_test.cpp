/// @file svpp_tcl_control_test.cpp
/// @brief Unit and end-to-end tests for `svpp::control::SimController`,
///        `svpp::control::WaveDumpManager`, `svpp::tcl::TclEngine`, CLI Tcl flags
///        (`-input`, `-do`, `-ucli -i`), and MCP `sim_script`.

#include <gtest/gtest.h>

#ifdef _WIN32
#include <process.h>
#define SVPP_POPEN _popen
#define SVPP_PCLOSE _pclose
#else
#include <sys/wait.h>
#include <unistd.h>
#define SVPP_POPEN popen
#define SVPP_PCLOSE pclose
#endif

#include <array>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "svpp/control/sim_controller.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/mcp/server.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"
#if defined(SVPP_HAS_TCL)
#include "svpp/tcl/tcl_engine.hpp"
#endif

namespace {

constexpr std::string_view kCounterDut = R"sv(
`timescale 1ns/1ps
module sub_block(input logic clk, input logic en, output logic [7:0] q);
  always_ff @(posedge clk) begin
    if (en) begin
      q <= q + 8'd1;
    end
  end
endmodule

module tb;
  logic clk = 1'b0;
  logic en = 1'b1;
  logic [7:0] cnt = 8'h00;
  logic [7:0] sub_q;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    if (en) begin
      cnt <= cnt + 8'd1;
    end
  end

  sub_block u_sub(.clk(clk), .en(en), .q(sub_q));

  initial begin
    #200;
    $display("DONE cnt=%0d", cnt);
    $finish;
  end
endmodule
)sv";

svpp::ir::SimDesign CompileCounterDut() {
  auto res = svpp::frontend::CompileString("counter_dut.sv", std::string(kCounterDut));
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  return std::move(*res);
}

std::filesystem::path MakeTempDir(std::string_view tag) {
  static std::atomic<uint64_t> seq{0};
#ifdef _WIN32
  const uint64_t pid = static_cast<uint64_t>(::_getpid());
#else
  const uint64_t pid = static_cast<uint64_t>(::getpid());
#endif
  std::error_code ec;
  const auto base = std::filesystem::temp_directory_path(ec);
  const auto dir = base / ("svpp_tcl_test_" + std::string(tag) + "_" + std::to_string(pid) + "_" +
                           std::to_string(seq.fetch_add(1u)));
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  return dir;
}

std::string RunCliCapture(const std::string& cmd, int& exit_code) {
  std::string out;
#ifdef _WIN32
  const std::string shell_cmd = "\"" + cmd + "\"";
  FILE* pipe = SVPP_POPEN(shell_cmd.c_str(), "r");
#else
  FILE* pipe = SVPP_POPEN(cmd.c_str(), "r");
#endif
  if (pipe == nullptr) {
    exit_code = -1;
    return out;
  }
  std::array<char, 512> buf{};
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
    out.append(buf.data());
  }
  const int st = SVPP_PCLOSE(pipe);
#ifdef _WIN32
  exit_code = st;
#else
  exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : st;
#endif
  return out;
}

TEST(SvppTclControlTest, TimeUnitsAndMultiRadixFormatting) {
  const svpp::ir::TimescaleInfo ts{.unit_exp = -9, .precision_exp = -12};
  auto t1 = svpp::control::ParseSimTimeTicks("10ns", ts);
  ASSERT_TRUE(t1.has_value());
  EXPECT_EQ(*t1, 10000u);

  auto t2 = svpp::control::ParseSimTimeTicks("2.5 ns", ts);
  ASSERT_TRUE(t2.has_value());
  EXPECT_EQ(*t2, 2500u);

  auto t3 = svpp::control::ParseSimTimeTicks("500ps", ts);
  ASSERT_TRUE(t3.has_value());
  EXPECT_EQ(*t3, 500u);

  auto bad = svpp::control::ParseSimTimeTicks("10zz", ts);
  EXPECT_FALSE(bad.has_value());

  const svpp::Logic4 val = svpp::Logic4::FromU64(16, 0x4142u, false);
  EXPECT_EQ(svpp::control::FormatLogic4Radix(val, svpp::control::SignalRadix::kHex), "4142");
  EXPECT_EQ(svpp::control::FormatLogic4Radix(val, svpp::control::SignalRadix::kBin),
            "0100000101000010");
  EXPECT_EQ(svpp::control::FormatLogic4Radix(val, svpp::control::SignalRadix::kUnsigned), "16706");
  EXPECT_EQ(svpp::control::FormatLogic4Radix(val, svpp::control::SignalRadix::kAscii), "AB");
}

TEST(SvppTclControlTest, WaveDumpManagerStreamsFstAndVcdSimultaneously) {
  auto design = CompileCounterDut();
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  kernel.SetPhaseHook(&dumps);

  const auto tmp = MakeTempDir("wavedump");
  const auto fst_file = tmp / "multi.fst";
  const auto vcd_file = tmp / "multi.vcd";

  auto db1 = dumps.OpenDatabase("f1", fst_file, svpp::control::DumpFormat::kFst, true);
  ASSERT_TRUE(db1.has_value()) << db1.error().Format();
  ASSERT_TRUE(dumps.AddProbe("f1", "tb", 0u, false).has_value());

  auto db2 = dumps.OpenDatabase("v1", vcd_file, svpp::control::DumpFormat::kVcd, false);
  ASSERT_TRUE(db2.has_value()) << db2.error().Format();
  ASSERT_TRUE(dumps.AddProbe("v1", "tb", 0u, false).has_value());

  svpp::control::SimController ctrl(design, kernel, dumps);
  auto r1 = ctrl.RunWithActions(30000u, false);  // 30ns at 1ps precision
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  ASSERT_TRUE(dumps.SetEnabled("v1", false, kernel.CurrentTime(), &kernel.State()).has_value());
  auto r2 = ctrl.RunWithActions(20000u, false);
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();

  kernel.SetPhaseHook(nullptr);
  ASSERT_TRUE(dumps.CloseAll().has_value());

  auto loaded_fst = svpp::wavedb::WaveDb::LoadFst(fst_file);
  ASSERT_TRUE(loaded_fst.has_value()) << loaded_fst.error().Format();
  EXPECT_GT(loaded_fst->Signals().size(), 0u);

  auto loaded_vcd = svpp::wavedb::WaveDb::LoadVcd(vcd_file);
  ASSERT_TRUE(loaded_vcd.has_value()) << loaded_vcd.error().Format();
  EXPECT_GT(loaded_vcd->Signals().size(), 0u);

  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}

TEST(SvppTclControlTest, TimeParsingAndFourStateRadixValueEdgeCases) {
  const svpp::ir::TimescaleInfo ts_10ps{.unit_exp = -9, .precision_exp = -11};
  const svpp::ir::TimescaleInfo ts_100ps{.unit_exp = -9, .precision_exp = -10};
  const svpp::ir::TimescaleInfo ts_1ns{.unit_exp = -9, .precision_exp = -9};
  EXPECT_EQ(svpp::control::FormatSimTimeTicks(5u, ts_10ps), "50ps");
  EXPECT_EQ(svpp::control::FormatSimTimeTicks(5u, ts_100ps), "500ps");

  // Exact >53-bit integer ns parsing (2^53 + 1 = 9007199254740993).
  auto exact53 = svpp::control::ParseSimTimeTicks("9007199254740993ns", ts_1ns);
  ASSERT_TRUE(exact53.has_value());
  EXPECT_EQ(*exact53, 9007199254740993ULL);

  // [2^63, 2^64) integer and floating-point parsing without llround UB.
  auto big_int = svpp::control::ParseSimTimeTicks("10000000000000000000ns", ts_1ns);
  ASSERT_TRUE(big_int.has_value());
  EXPECT_EQ(*big_int, 10000000000000000000ULL);
  auto big_fp = svpp::control::ParseSimTimeTicks("10000000000000000000.0ns", ts_1ns);
  ASSERT_TRUE(big_fp.has_value());
  EXPECT_GT(*big_fp, (1ULL << 63));

  // Wide 128-bit signed +2^63 formats positive decimal.
  auto wide_pos =
      svpp::control::ParseSignalValue("128'h00000000000000008000000000000000", 128u, true);
  ASSERT_TRUE(wide_pos.has_value());
  EXPECT_EQ(svpp::control::FormatLogic4Radix(*wide_pos, svpp::control::SignalRadix::kDec),
            "9223372036854775808");

  // `-radix signed` on unsigned vector.
  const svpp::Logic4 uff = svpp::Logic4::FromU64(8u, 0xFFu, false);
  EXPECT_EQ(svpp::control::FormatLogic4Radix(uff, svpp::control::SignalRadix::kDec), "255");
  EXPECT_EQ(svpp::control::FormatLogic4Radix(uff, svpp::control::SignalRadix::kSigned), "-1");

  // Mixed x+z hex nibble emits uppercase 'X'; FormatAscii on unknown bits emits '?'.
  auto mixed_xz = svpp::control::ParseSignalValue("4'bxxzz", 4u, false);
  ASSERT_TRUE(mixed_xz.has_value());
  EXPECT_EQ(svpp::control::FormatLogic4Radix(*mixed_xz, svpp::control::SignalRadix::kHex), "X");
  auto unk_ascii = svpp::control::ParseSignalValue("8'b0100000x", 8u, false);
  ASSERT_TRUE(unk_ascii.has_value());
  EXPECT_EQ(svpp::control::FormatLogic4Radix(*unk_ascii, svpp::control::SignalRadix::kAscii), "?");

  // Unsized '1, 'x, 'z fill full width.
  auto fill1 = svpp::control::ParseSignalValue("'1", 16u, false);
  ASSERT_TRUE(fill1.has_value());
  EXPECT_EQ(svpp::control::FormatLogic4Radix(*fill1, svpp::control::SignalRadix::kHex), "ffff");
  auto fillx = svpp::control::ParseSignalValue("'x", 8u, false);
  ASSERT_TRUE(fillx.has_value());
  EXPECT_EQ(svpp::control::FormatLogic4Radix(*fillx, svpp::control::SignalRadix::kBin), "xxxxxxxx");
  auto fillz = svpp::control::ParseSignalValue("'z", 8u, false);
  ASSERT_TRUE(fillz.has_value());
  EXPECT_EQ(svpp::control::FormatLogic4Radix(*fillz, svpp::control::SignalRadix::kBin), "zzzzzzzz");

  // Leading-zero decimal `"010"` parses as 10 (not octal 8).
  auto dec010 = svpp::control::ParseSignalValue("010", 8u, false);
  ASSERT_TRUE(dec010.has_value());
  EXPECT_EQ(svpp::control::FormatLogic4Radix(*dec010, svpp::control::SignalRadix::kDec), "10");

  // Wide >64-bit `0x...` parsing.
  auto wide_hex =
      svpp::control::ParseSignalValue("0x123456789abcdef01122334455667788", 128u, false);
  ASSERT_TRUE(wide_hex.has_value());
  EXPECT_EQ(svpp::control::FormatLogic4Radix(*wide_hex, svpp::control::SignalRadix::kHex),
            "123456789abcdef01122334455667788");
}

TEST(SvppTclControlTest, WaveDumpManagerHardeningAndAttachDetach) {
  constexpr std::string_view kMemDut = R"sv(
`timescale 1ns/1ps
module tb;
  logic clk = 1'b0;
  logic [7:0] cnt = 8'h00;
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
  class CountingHook final : public svpp::sim::PhaseHook {
   public:
    size_t changes = 0;
    void OnValueChange(uint64_t, uint32_t, svpp::SignalId, const svpp::Logic4&,
                       svpp::ProcessId) override {
      ++changes;
    }
  };

  auto compiled = svpp::frontend::CompileString("mem_dump.sv", std::string(kMemDut));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();
  svpp::ir::SimDesign design = std::move(*compiled);
  svpp::sim::Kernel kernel(design);
  CountingHook upstream;
  kernel.SetPhaseHook(&upstream);

  const auto tmp = MakeTempDir("wavedump_harden");
  const auto fst_file = tmp / "resync.fst";
  const auto vcd_file = tmp / "nomem.vcd";
  const auto ext_file = tmp / "external.fst";

  svpp::control::WaveDumpManager dumps(design);
  dumps.RegisterExternalPath(ext_file);
  EXPECT_TRUE(dumps.HasActivePath(ext_file));
  EXPECT_FALSE(
      dumps.OpenDatabase("ext_dup", ext_file, svpp::control::DumpFormat::kFst).has_value());

  dumps.Attach(kernel);
  EXPECT_EQ(kernel.GetPhaseHook(), &dumps);
  dumps.SetChainedHook(&dumps);  // Must ignore self-cycle cleanly.

  ASSERT_TRUE(
      dumps.OpenDatabase("f1", fst_file, svpp::control::DumpFormat::kFst, true).has_value());
  EXPECT_FALSE(
      dumps.OpenDatabase("f1_dup_path", fst_file, svpp::control::DumpFormat::kFst).has_value());
  ASSERT_TRUE(dumps.AddProbe("f1", "tb", 0u, false).has_value());

  ASSERT_TRUE(
      dumps.OpenDatabase("v1", vcd_file, svpp::control::DumpFormat::kVcd, false).has_value());
  ASSERT_TRUE(dumps.AddProbe("v1", "tb", 0u, false).has_value());

  svpp::control::SimController ctrl(design, kernel, dumps);
  ASSERT_TRUE(ctrl.RunWithActions(15000u, false).has_value());

  // Late `AddProbe` on materialized DB must fail WITHOUT disabling the DB.
  EXPECT_FALSE(dumps.AddProbe("f1", "tb.cnt", 0u, false).has_value());
  for (const auto& info : dumps.ListDatabases()) {
    if (info.name == "f1") {
      EXPECT_TRUE(info.opened);
      EXPECT_TRUE(info.enabled);
    }
  }

  // FST disable -> toggle -> enable re-syncs current signal value.
  ASSERT_TRUE(dumps.SetEnabled("f1", false, kernel.CurrentTime(), &kernel.State()).has_value());
  ASSERT_TRUE(ctrl.RunWithActions(20000u, false).has_value());
  const auto cnt_at_resume = ctrl.GetSignal("tb.cnt", svpp::control::SignalRadix::kDec);
  ASSERT_TRUE(cnt_at_resume.has_value());
  const uint64_t resume_time = kernel.CurrentTime();
  ASSERT_TRUE(dumps.SetEnabled("f1", true, resume_time, &kernel.State()).has_value());
  ASSERT_TRUE(ctrl.RunWithActions(15000u, false).has_value());

  dumps.Detach();
  EXPECT_EQ(kernel.GetPhaseHook(), &upstream);
  EXPECT_GT(upstream.changes, 0u);
  ASSERT_TRUE(dumps.CloseAll().has_value());

  auto loaded_fst = svpp::wavedb::WaveDb::LoadFst(fst_file);
  ASSERT_TRUE(loaded_fst.has_value()) << loaded_fst.error().Format();
  const auto cnt_id = loaded_fst->FindSignal("tb.cnt");
  ASSERT_TRUE(cnt_id.has_value());
  const auto sampled = loaded_fst->ValueAt(*cnt_id, resume_time);
  ASSERT_TRUE(sampled.has_value());
  EXPECT_EQ(svpp::control::FormatLogic4Radix(sampled->value, svpp::control::SignalRadix::kDec),
            cnt_at_resume->formatted);

  // VCD opened with `include_memories = false` must exclude `mem` declarations/dumps.
  std::ifstream vcd_ifs(vcd_file, std::ios::binary);
  std::ostringstream vcd_ss;
  vcd_ss << vcd_ifs.rdbuf();
  const std::string vcd_text = vcd_ss.str();
  EXPECT_NE(vcd_text.find("$var"), std::string::npos);
  EXPECT_EQ(vcd_text.find("mem[0]"), std::string::npos);

  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}

TEST(SvppTclControlTest, WaveDumpManagerDumpOffOnResyncsBothVcdAndFst) {
  auto design = CompileCounterDut();
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  dumps.Attach(kernel);

  const auto tmp = MakeTempDir("dumpon_resync");
  const auto fst_file = tmp / "dumpon.fst";
  const auto vcd_file = tmp / "dumpon.vcd";

  ASSERT_TRUE(
      dumps.OpenDatabase("f1", fst_file, svpp::control::DumpFormat::kFst, true).has_value());
  ASSERT_TRUE(dumps.AddProbe("f1", "tb", 0u, false).has_value());
  ASSERT_TRUE(
      dumps.OpenDatabase("v1", vcd_file, svpp::control::DumpFormat::kVcd, false).has_value());
  ASSERT_TRUE(dumps.AddProbe("v1", "tb", 0u, false).has_value());

  svpp::control::SimController ctrl(design, kernel, dumps);
  ASSERT_TRUE(ctrl.RunWithActions(15000u, false).has_value());

  dumps.OnDumpControl(svpp::sim::DumpControlEvent{
      .kind = svpp::sim::DumpControlEvent::Kind::kDumpOff, .time = kernel.CurrentTime()});
  ASSERT_TRUE(ctrl.RunWithActions(22000u, false).has_value());  // cnt toggles while dump is off
  const auto cnt_at_on = ctrl.GetSignal("tb.cnt", svpp::control::SignalRadix::kDec);
  ASSERT_TRUE(cnt_at_on.has_value());
  const uint64_t on_time = kernel.CurrentTime();
  dumps.OnDumpControl(svpp::sim::DumpControlEvent{
      .kind = svpp::sim::DumpControlEvent::Kind::kDumpOn, .time = on_time});
  ASSERT_TRUE(ctrl.RunWithActions(1000u, false).has_value());  // no clock edge after $dumpon

  dumps.Detach();
  ASSERT_TRUE(dumps.CloseAll().has_value());

  auto loaded_fst = svpp::wavedb::WaveDb::LoadFst(fst_file);
  ASSERT_TRUE(loaded_fst.has_value()) << loaded_fst.error().Format();
  const auto fst_cnt = loaded_fst->FindSignal("tb.cnt");
  ASSERT_TRUE(fst_cnt.has_value());
  const auto fst_val = loaded_fst->ValueAt(*fst_cnt, on_time);
  ASSERT_TRUE(fst_val.has_value());
  EXPECT_EQ(svpp::control::FormatLogic4Radix(fst_val->value, svpp::control::SignalRadix::kDec),
            cnt_at_on->formatted);

  auto loaded_vcd = svpp::wavedb::WaveDb::LoadVcd(vcd_file);
  ASSERT_TRUE(loaded_vcd.has_value()) << loaded_vcd.error().Format();
  const auto vcd_cnt = loaded_vcd->FindSignal("tb.cnt");
  ASSERT_TRUE(vcd_cnt.has_value());
  const auto vcd_val = loaded_vcd->ValueAt(*vcd_cnt, on_time);
  ASSERT_TRUE(vcd_val.has_value());
  EXPECT_EQ(svpp::control::FormatLogic4Radix(vcd_val->value, svpp::control::SignalRadix::kDec),
            cnt_at_on->formatted);

  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}

TEST(SvppTclControlTest, WaveDumpManagerStateTransitions) {
  auto design = CompileCounterDut();
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  dumps.Attach(kernel);

  const auto tmp = MakeTempDir("wavedump_fsm");
  const auto paused_fst = tmp / "paused_first.fst";
  const auto toggled_vcd = tmp / "toggled_pending.vcd";

  auto find_info = [&](std::string_view name) -> std::optional<svpp::control::DumpDatabaseInfo> {
    for (const auto& info : dumps.ListDatabases()) {
      if (info.name == name) {
        return info;
      }
    }
    return std::nullopt;
  };

  // 1. Open -> kPending (not materialized yet, enabled=true).
  ASSERT_TRUE(
      dumps.OpenDatabase("p1", paused_fst, svpp::control::DumpFormat::kFst, true).has_value());
  {
    const auto info = find_info("p1");
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->state, svpp::control::DbState::kPending);
    EXPECT_FALSE(info->opened);
    EXPECT_TRUE(info->enabled);
  }

  // 2. Pause BEFORE first delta: kPending -> kPaused (still unmaterialized; probes still allowed).
  ASSERT_TRUE(dumps.SetEnabled("p1", false, 0u, nullptr).has_value());
  ASSERT_TRUE(dumps.SetEnabled("p1", false, 0u, nullptr).has_value());  // Idempotent pause.
  ASSERT_TRUE(dumps.AddProbe("p1", "tb", 0u, false).has_value());
  {
    const auto info = find_info("p1");
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->state, svpp::control::DbState::kPaused);
    EXPECT_FALSE(info->opened);
    EXPECT_FALSE(info->enabled);
  }

  // 3. Second DB: kPending -> kPaused -> kPending before materialization, then -> kStreaming.
  ASSERT_TRUE(
      dumps.OpenDatabase("v1", toggled_vcd, svpp::control::DumpFormat::kVcd, false).has_value());
  ASSERT_TRUE(dumps.SetEnabled("v1", false, 0u, nullptr).has_value());
  ASSERT_TRUE(dumps.SetEnabled("v1", true, 0u, nullptr).has_value());
  ASSERT_TRUE(dumps.AddProbe("v1", "tb", 0u, false).has_value());
  {
    const auto info = find_info("v1");
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->state, svpp::control::DbState::kPending);
    EXPECT_FALSE(info->opened);
    EXPECT_TRUE(info->enabled);
  }

  // 4. First run materializes p1 (still kPaused) and v1 (now kStreaming).
  svpp::control::SimController ctrl(design, kernel, dumps);
  ASSERT_TRUE(ctrl.RunWithActions(25000u, false).has_value());
  // Repeated MaterializePending must be a no-op (no double header).
  ASSERT_TRUE(dumps.MaterializePending(kernel.CurrentTime(), kernel.State()).has_value());
  {
    const auto p1 = find_info("p1");
    ASSERT_TRUE(p1.has_value());
    EXPECT_EQ(p1->state, svpp::control::DbState::kPaused);
    EXPECT_TRUE(p1->opened);
    EXPECT_FALSE(p1->enabled);
    EXPECT_FALSE(dumps.AddProbe("p1", "tb.cnt", 0u, false).has_value());

    const auto v1 = find_info("v1");
    ASSERT_TRUE(v1.has_value());
    EXPECT_EQ(v1->state, svpp::control::DbState::kStreaming);
    EXPECT_TRUE(v1->opened);
    EXPECT_TRUE(v1->enabled);
  }

  // 5. Resume p1: kPaused -> kStreaming, resyncs current value and records subsequent toggles.
  const uint64_t resume_time = kernel.CurrentTime();
  const auto cnt_at_resume = ctrl.GetSignal("tb.cnt", svpp::control::SignalRadix::kDec);
  ASSERT_TRUE(cnt_at_resume.has_value());
  ASSERT_TRUE(dumps.SetEnabled("p1", true, resume_time, &kernel.State()).has_value());
  ASSERT_TRUE(dumps.SetEnabled("p1", true, resume_time, &kernel.State()).has_value());
  {
    const auto p1 = find_info("p1");
    ASSERT_TRUE(p1.has_value());
    EXPECT_EQ(p1->state, svpp::control::DbState::kStreaming);
    EXPECT_TRUE(p1->opened);
    EXPECT_TRUE(p1->enabled);
  }
  ASSERT_TRUE(ctrl.RunWithActions(20000u, false).has_value());
  const uint64_t close_time = kernel.CurrentTime();
  const auto cnt_at_close = ctrl.GetSignal("tb.cnt", svpp::control::SignalRadix::kDec);
  ASSERT_TRUE(cnt_at_close.has_value());

  // 6. Close p1 -> kClosed: idempotent close, rejects enable/probe/flush, ignores writes.
  ASSERT_TRUE(dumps.CloseDatabase("p1").has_value());
  EXPECT_FALSE(find_info("p1").has_value());
  EXPECT_FALSE(dumps.HasActivePath(paused_fst));
  ASSERT_TRUE(dumps.CloseDatabase("p1").has_value());  // Idempotent second close.
  EXPECT_FALSE(dumps.SetEnabled("p1", true, close_time, &kernel.State()).has_value());
  EXPECT_FALSE(dumps.SetEnabled("p1", false, close_time, &kernel.State()).has_value());
  EXPECT_FALSE(dumps.AddProbe("p1", "tb", 0u, false).has_value());
  EXPECT_FALSE(dumps.FlushDatabase("p1").has_value());
  // Wildcard ops and phase hooks must ignore closed p1 cleanly.
  ASSERT_TRUE(dumps.SetEnabled("*", true, close_time, &kernel.State()).has_value());
  ASSERT_TRUE(dumps.FlushDatabase("*").has_value());
  ASSERT_TRUE(dumps.MaterializePending(close_time, kernel.State()).has_value());
  dumps.OnValueChange(close_time + 1000u, 0u, svpp::SignalId(0), svpp::Logic4::FromU64(1, 1, false),
                      svpp::ProcessId(0));
  dumps.OnDumpControl(svpp::sim::DumpControlEvent{
      .kind = svpp::sim::DumpControlEvent::Kind::kDumpOn, .time = close_time + 1000u});

  // Continuing simulation must not alter closed p1, while v1 still streams.
  ASSERT_TRUE(ctrl.RunWithActions(20000u, false).has_value());
  dumps.Detach();
  ASSERT_TRUE(dumps.CloseAll().has_value());

  // Verify p1 has no transitions between t=0 and resume_time, resyncs at resume_time, and stops
  // cleanly at close_time.
  auto loaded_fst = svpp::wavedb::WaveDb::LoadFst(paused_fst);
  ASSERT_TRUE(loaded_fst.has_value()) << loaded_fst.error().Format();
  const auto fst_cnt = loaded_fst->FindSignal("tb.cnt");
  ASSERT_TRUE(fst_cnt.has_value());
  const auto val_mid_pause = loaded_fst->ValueAt(*fst_cnt, 15000u);
  ASSERT_TRUE(val_mid_pause.has_value());
  EXPECT_EQ(
      svpp::control::FormatLogic4Radix(val_mid_pause->value, svpp::control::SignalRadix::kDec),
      "0");
  const auto val_at_resume = loaded_fst->ValueAt(*fst_cnt, resume_time);
  ASSERT_TRUE(val_at_resume.has_value());
  EXPECT_EQ(
      svpp::control::FormatLogic4Radix(val_at_resume->value, svpp::control::SignalRadix::kDec),
      cnt_at_resume->formatted);
  const auto val_after_close = loaded_fst->ValueAt(*fst_cnt, close_time + 15000u);
  ASSERT_TRUE(val_after_close.has_value());
  EXPECT_EQ(
      svpp::control::FormatLogic4Radix(val_after_close->value, svpp::control::SignalRadix::kDec),
      cnt_at_close->formatted);

  auto loaded_vcd = svpp::wavedb::WaveDb::LoadVcd(toggled_vcd);
  ASSERT_TRUE(loaded_vcd.has_value()) << loaded_vcd.error().Format();
  const auto vcd_cnt = loaded_vcd->FindSignal("tb.cnt");
  ASSERT_TRUE(vcd_cnt.has_value());
  const auto vcd_end = loaded_vcd->ValueAt(*vcd_cnt, kernel.CurrentTime());
  ASSERT_TRUE(vcd_end.has_value());
  EXPECT_NE(svpp::control::FormatLogic4Radix(vcd_end->value, svpp::control::SignalRadix::kDec),
            cnt_at_close->formatted);

  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}

TEST(SvppTclControlTest, PolicyDanglingSymlinkEscapeAndForceScheduleValidation) {
  auto design = CompileCounterDut();
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  svpp::control::SimController ctrl(design, kernel, dumps);

  // `cancel_ticks >= repeat_ticks` and `-repeat 0` must be rejected.
  EXPECT_FALSE(
      ctrl.ApplyForce("tb.en", "1'b0", svpp::control::ForceMode::kFreeze, std::nullopt, 12u, 5u)
          .has_value());
  EXPECT_FALSE(
      ctrl.ApplyForce("tb.en", "1'b0", svpp::control::ForceMode::kFreeze, std::nullopt, 5u, 5u)
          .has_value());
  EXPECT_FALSE(ctrl.ApplyForce("tb.en", "1'b0", svpp::control::ForceMode::kFreeze, std::nullopt,
                               std::nullopt, 0u)
                   .has_value());

#ifndef _WIN32
  const auto tmp = MakeTempDir("symlink_escape");
  const auto sandbox_dir = tmp / "sandbox";
  const auto outside_dir = tmp / "outside";
  std::error_code ec;
  std::filesystem::create_directories(sandbox_dir, ec);
  std::filesystem::create_directories(outside_dir, ec);
  const auto escape_link = sandbox_dir / "link.vcd";
  std::filesystem::create_symlink(outside_dir / "escaped.vcd", escape_link, ec);
  ASSERT_FALSE(ec) << ec.message();

  svpp::control::ControlPolicy pol;
  pol.allow_file_io = true;
  pol.allowed_io_root = sandbox_dir;
  ctrl.SetPolicy(pol);

  EXPECT_FALSE(ctrl.ValidateIoPath(escape_link, "wave").has_value());
  EXPECT_TRUE(ctrl.ValidateIoPath(sandbox_dir / "ok.vcd", "wave").has_value());
  std::filesystem::remove_all(tmp, ec);
#endif
}

TEST(SvppTclControlTest, McpSimScriptExecutesControlCommands) {
  svpp::mcp::McpServer server;
  const std::string open_req =
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"session_open","arguments":{"source":"`timescale 1ns/1ps\nmodule m; logic [7:0] x = 8'h05; initial begin #10 x = 8'h2A; #20 $finish; end endmodule\n"}}})";
  const auto open_resp_opt = server.HandleLine(open_req);
  ASSERT_TRUE(open_resp_opt.has_value());
  const std::string& open_resp = *open_resp_opt;
  ASSERT_NE(open_resp.find("sess-1"), std::string::npos) << open_resp;

  const std::string script_req =
      R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sim_script","arguments":{"session_id":"sess-1","script":"run 15ns; get -radix hex m.x"}}})";
  const auto script_resp_opt = server.HandleLine(script_req);
  ASSERT_TRUE(script_resp_opt.has_value());
  const std::string& script_resp = *script_resp_opt;
  EXPECT_NE(script_resp.find("\\\"ok\\\":true"), std::string::npos) << script_resp;
  EXPECT_NE(script_resp.find("2a"), std::string::npos) << script_resp;
}

#if defined(SVPP_HAS_TCL)

TEST(SvppTclControlTest, TclEngineControlFlowForceScopeAndIntrospection) {
  auto design = CompileCounterDut();
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  kernel.SetPhaseHook(&dumps);
  svpp::control::SimController ctrl(design, kernel, dumps);

  std::ostringstream out;
  std::ostringstream err;
  svpp::tcl::TclOptions opts;
  opts.flavor = svpp::tcl::TclFlavor::kAuto;
  opts.out = &out;
  opts.err = &err;
  auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
  ASSERT_TRUE(eng.has_value()) << eng.error().Format();

  const std::string script = R"tcl(
    scope tb
    set sc [scope]
    puts "SCOPE=$sc"
    run 25ns
    set c1 [get -radix dec cnt]
    puts "C1=$c1 TIME=[now]"
    force en 0 -cancel 20ns
    puts "FORCES=[show -forces]"
    run 15ns
    set c2 [examine -radix dec cnt]
    puts "C2=$c2"
    run 25ns
    set c3 [value -radix dec cnt]
    puts "C3=$c3"
    puts "DRIVERS=[llength [drivers cnt]]"
    puts "SIGS=[llength [find -signals -scoped *]]"
    puts "DESC=[describe cnt]"
    quit 0
  )tcl";

  auto res = (*eng)->EvalString(script);
  kernel.SetPhaseHook(nullptr);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_TRUE((*eng)->QuitRequested());
  EXPECT_EQ((*eng)->ExitCode(), 0);

  const std::string text = out.str();
  EXPECT_NE(text.find("SCOPE=tb"), std::string::npos) << text;
  EXPECT_NE(text.find("C1=3 TIME=25000ps"), std::string::npos) << text;
  EXPECT_NE(text.find("FORCES=tb.en="), std::string::npos) << text;
  // While `en` was forced to 0 for 20ns (25ns..45ns), `cnt` remained 3 at t=40ns.
  EXPECT_NE(text.find("C2=3"), std::string::npos) << text;
  // After `-cancel 20ns` auto-released `en` at 45ns, `cnt` resumed counting at 45ns, 55ns, 65ns.
  EXPECT_NE(text.find("C3=6"), std::string::npos) << text;
  EXPECT_NE(text.find("DRIVERS=1"), std::string::npos) << text;
  EXPECT_NE(text.find("DESC=tb.cnt"), std::string::npos) << text;
}

TEST(SvppTclControlTest, TclEngineStopActionTrampolineAndWhen) {
  auto design = CompileCounterDut();
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  kernel.SetPhaseHook(&dumps);
  svpp::control::SimController ctrl(design, kernel, dumps);

  std::ostringstream out;
  svpp::tcl::TclOptions opts;
  opts.out = &out;
  auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
  ASSERT_TRUE(eng.has_value()) << eng.error().Format();

  const std::string script = R"tcl(
    set hits 0
    when {tb.cnt == 8'd4} {
      incr hits
      puts "WHEN_HIT=$hits AT=[now] CNT=[get -radix dec tb.cnt]"
    }
    stop -time 60ns -command {
      puts "TIME_STOP AT=[now] HITS=$hits"
    }
    run 100ns
  )tcl";

  auto res = (*eng)->EvalString(script);
  kernel.SetPhaseHook(nullptr);
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const std::string text = out.str();
  EXPECT_NE(text.find("WHEN_HIT=1 AT=35000ps CNT=4"), std::string::npos) << text;
  EXPECT_NE(text.find("TIME_STOP AT=60000ps HITS=1"), std::string::npos) << text;
  EXPECT_EQ(kernel.CurrentTime(), 60000u);
}

TEST(SvppTclControlTest, TclEngineDumpDatabaseDoAndCheckpoint) {
  auto design = CompileCounterDut();
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  kernel.SetPhaseHook(&dumps);
  svpp::control::SimController ctrl(design, kernel, dumps);

  const auto tmp = MakeTempDir("tcl_dump_ckpt");
  const auto fst_path = tmp / "ucli.fst";
  const auto vcd_path = tmp / "do_wave.vcd";
  const auto ckpt_path = tmp / "state.ckpt";
  const auto sub_do = tmp / "sub.do";
  {
    std::ofstream ofs(sub_do);
    ofs << "puts \"DO_ARG1=$1 DO_ARG2=$2\"\n";
    ofs << "run $1\n";
  }

  std::ostringstream out;
  svpp::tcl::TclOptions opts;
  opts.out = &out;
  auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
  ASSERT_TRUE(eng.has_value()) << eng.error().Format();

  std::ostringstream script;
  script << "dump -file {" << fst_path.string() << "} -type fst\n"
         << "dump -add tb -depth 2\n"
         << "vcd file {" << vcd_path.string() << "}\n"
         << "vcd add -r tb\n"
         << "do {" << sub_do.string() << "} 25ns hello\n"
         << "save {" << ckpt_path.string() << "}\n"
         << "set saved_cnt [get -radix dec tb.cnt]\n"
         << "run 30ns\n"
         << "set later_cnt [get -radix dec tb.cnt]\n"
         << "restore {" << ckpt_path.string() << "}\n"
         << "set restored_cnt [get -radix dec tb.cnt]\n"
         << "puts \"SAVED=$saved_cnt LATER=$later_cnt RESTORED=$restored_cnt\"\n"
         << "database -flush -all\n"
         << "database -close -all\n";

  auto res = (*eng)->EvalString(script.str());
  kernel.SetPhaseHook(nullptr);
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const std::string text = out.str();
  EXPECT_NE(text.find("DO_ARG1=25ns DO_ARG2=hello"), std::string::npos) << text;
  EXPECT_NE(text.find("SAVED=3 LATER=6 RESTORED=3"), std::string::npos) << text;
  EXPECT_TRUE(std::filesystem::exists(fst_path));
  EXPECT_TRUE(std::filesystem::exists(vcd_path));

  auto loaded_fst = svpp::wavedb::WaveDb::LoadFst(fst_path);
  ASSERT_TRUE(loaded_fst.has_value()) << loaded_fst.error().Format();
  auto loaded_vcd = svpp::wavedb::WaveDb::LoadVcd(vcd_path);
  ASSERT_TRUE(loaded_vcd.has_value()) << loaded_vcd.error().Format();

  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}

TEST(SvppTclControlTest, TclSafeInterpBlocksExecAndSelfDeleteNoUaf) {
  auto design = CompileCounterDut();
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  kernel.SetPhaseHook(&dumps);
  svpp::control::SimController ctrl(design, kernel, dumps);

  std::ostringstream out;
  svpp::tcl::TclOptions opts;
  opts.safe_interp = true;
  opts.out = &out;
  auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
  ASSERT_TRUE(eng.has_value()) << eng.error().Format();

  auto bad_exec = (*eng)->EvalString("exec echo should_fail");
  EXPECT_FALSE(bad_exec.has_value());

  // Self-deleting a registered command inside a stop callback must not UAF.
  auto ok = (*eng)->EvalString(R"tcl(
    stop -time 10ns -command {
      rename ::svpp::time ""
      puts "DELETED_OK"
    }
    run 20ns
  )tcl");
  kernel.SetPhaseHook(nullptr);
  ASSERT_TRUE(ok.has_value()) << ok.error().Format();
  EXPECT_NE(out.str().find("DELETED_OK"), std::string::npos);
}

TEST(SvppTclControlTest, TclEngineQuitInsideWhenConditionHaltsImmediately) {
  auto design = CompileCounterDut();
  svpp::sim::Kernel kernel(design);
  svpp::control::WaveDumpManager dumps(design);
  dumps.Attach(kernel);
  svpp::control::SimController ctrl(design, kernel, dumps);

  std::ostringstream out;
  svpp::tcl::TclOptions opts;
  opts.out = &out;
  auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
  ASSERT_TRUE(eng.has_value()) << eng.error().Format();

  auto res = (*eng)->EvalString(
      "when {[get -radix dec tb.cnt] >= 1 && [quit 9]} { puts NEVER }\nrun 200ns");
  dumps.Detach();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_TRUE((*eng)->QuitRequested());
  EXPECT_EQ((*eng)->ExitCode(), 9);
  EXPECT_LT(kernel.CurrentTime(), 50000u);
  EXPECT_EQ(out.str().find("NEVER"), std::string::npos) << out.str();
}

TEST(SvppTclControlTest, CliBatchInputDoAndUcliEndToEnd) {
  const auto tmp = MakeTempDir("cli_e2e");
  const auto sv_file = tmp / "dut.sv";
  const auto tcl_file = tmp / "run.tcl";
  {
    std::ofstream ofs(sv_file);
    ofs << kCounterDut;
  }
  {
    std::ofstream ofs(tcl_file);
    ofs << "run 25ns\n"
        << "puts \"CLI_CNT=[get -radix dec tb.cnt]\"\n"
        << "quit 0\n";
  }

  const std::string bin = SVPP_CLI_BIN_PATH;
  int rc1 = -1;
  const std::string out1 = RunCliCapture(
      "\"" + bin + "\" -input \"" + tcl_file.string() + "\" \"" + sv_file.string() + "\" 2>&1",
      rc1);
  EXPECT_EQ(rc1, 0) << out1;
  EXPECT_NE(out1.find("CLI_CNT=3"), std::string::npos) << out1;

  int rc2 = -1;
  const std::string out2 = RunCliCapture(
      "\"" + bin + "\" -do \"run 35ns; puts DO_CNT=[get -radix dec tb.cnt]; quit 0\" \"" +
          sv_file.string() + "\" 2>&1",
      rc2);
  EXPECT_EQ(rc2, 0) << out2;
  EXPECT_NE(out2.find("DO_CNT=4"), std::string::npos) << out2;

  int rc3 = -1;
  const std::string out3 = RunCliCapture(
      "\"" + bin + "\" -ucli -i \"" + tcl_file.string() + "\" \"" + sv_file.string() + "\" 2>&1",
      rc3);
  EXPECT_EQ(rc3, 0) << out3;
  EXPECT_NE(out3.find("CLI_CNT=3"), std::string::npos) << out3;

  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}

TEST(SvppTclControlTest, TclFinalBlocksSlashPathsScopeTopsShmDumpFidAndNestedDirs) {
  constexpr const char* kFinalDut = R"sv(
`timescale 1ns/1ps
module sub_unit;
  logic [7:0] val = 8'h3C;
endmodule

module tb;
  logic clk = 0;
  logic [7:0] cnt = 8'd0;
  sub_unit u_sub();
  always #5 clk = ~clk;
  always @(posedge clk) cnt <= cnt + 8'd1;
  final begin
    $display("FINAL_BLOCK_EXECUTED cnt=%0d", cnt);
  end
endmodule
)sv";

  auto compiled = svpp::frontend::CompileString("final_dut.sv", std::string(kFinalDut));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();
  svpp::sim::Kernel kernel(*compiled);
  svpp::control::WaveDumpManager dumps(*compiled);
  dumps.Attach(kernel);
  svpp::control::SimController ctrl(*compiled, kernel, dumps);

  // Verify escaped-identifier `/` preservation in `ResolvePath`.
  EXPECT_EQ(ctrl.ResolvePath("/tb/u_sub/val"), "tb.u_sub.val");
  EXPECT_EQ(ctrl.ResolvePath("tb/\\a/b /sig"), "tb.\\a/b .sig");

  const auto tmp = MakeTempDir("l8_l9_tcl");
  // Nested nonexistent parent directories test L9 `EnsureParentDir` for FST/VCD/WaveDumpManager.
  const auto shm_fst = tmp / "nested_a" / "deep" / "shm_wave.fst";
  const auto fid_vcd = tmp / "nested_b" / "deep" / "fid_wave.vcd";

  std::ostringstream out;
  svpp::tcl::TclOptions opts;
  opts.out = &out;
  opts.flavor = svpp::tcl::TclFlavor::kAuto;
  auto eng = svpp::tcl::TclEngine::Create(ctrl, opts);
  ASSERT_TRUE(eng.has_value()) << eng.error().Format();

  std::ostringstream script;
  script << "puts TOPS=[scope -tops]\n"
         << "scope /tb/u_sub\n"
         << "puts CUR=[scope]\n"
         << "puts REL_VAL=[get -radix hex val]\n"
         << "puts SLASH_VAL=[get -radix hex /tb/u_sub/val]\n"
         << "database -open -shm -into {" << shm_fst.string() << "} -default\n"
         << "probe -create -shm /tb\n"
         << "set f2 [dump -file {" << fid_vcd.string() << "} -type vcd]\n"
         << "dump -fid $f2 -add /tb\n"
         << "run 25ns\n"
         << "dump -fid $f2 -disable\n"
         << "run 10ns\n"
         << "dump -fid $f2 -enable\n"
         << "dump -fid $f2 -flush\n"
         << "dump -fid $f2 -close\n"
         << "finish\n";

  auto res = (*eng)->EvalString(script.str());
  dumps.Detach();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const std::string text = out.str();
  EXPECT_NE(text.find("TOPS=tb"), std::string::npos) << text;
  EXPECT_NE(text.find("CUR=tb.u_sub"), std::string::npos) << text;
  EXPECT_NE(text.find("REL_VAL=3c"), std::string::npos) << text;
  EXPECT_NE(text.find("SLASH_VAL=3c"), std::string::npos) << text;
  EXPECT_NE(text.find("FINAL_BLOCK_EXECUTED cnt=4"), std::string::npos) << text;
  EXPECT_TRUE(std::filesystem::exists(shm_fst));
  EXPECT_TRUE(std::filesystem::exists(fid_vcd));

  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}

#else  // !SVPP_HAS_TCL

TEST(SvppTclControlTest, CliTclFlagsExitUnsupportedWhenBuiltWithoutTcl) {
  const auto tmp = MakeTempDir("no_tcl_flags");
  const auto sv_file = tmp / "dut.sv";
  const auto tcl_file = tmp / "run.tcl";
  const auto fst_file = tmp / "untouched.fst";
  {
    std::ofstream ofs(sv_file);
    ofs << kCounterDut;
  }
  {
    std::ofstream ofs(tcl_file);
    ofs << "run 10ns\n";
  }
  {
    std::ofstream ofs(fst_file, std::ios::binary);
    ofs << "SENTINEL_FST_BYTES";
  }

  const std::string bin = SVPP_CLI_BIN_PATH;
  const std::vector<std::string> cmds = {
      "\"" + bin + "\" -input \"" + tcl_file.string() + "\" --fst \"" + fst_file.string() +
          "\" \"" + sv_file.string() + "\" 2>&1",
      "\"" + bin + "\" -do \"run 10ns\" \"" + sv_file.string() + "\" 2>&1",
      "\"" + bin + "\" -ucli \"" + sv_file.string() + "\" 2>&1",
      "\"" + bin + "\" -tcl \"" + sv_file.string() + "\" 2>&1",
      "\"" + bin + "\" --tcl-flavor=ucli \"" + sv_file.string() + "\" 2>&1",
  };
  for (const auto& cmd : cmds) {
    int rc = -1;
    const std::string out = RunCliCapture(cmd, rc);
    EXPECT_EQ(rc, static_cast<int>(svpp::ExitCode::kUnsupported)) << cmd << "\n" << out;
  }

  // Early SVPP_ENABLE_TCL=OFF check must not truncate `--fst`.
  {
    std::ifstream ifs(fst_file, std::ios::binary);
    std::ostringstream ss;
    ss << ifs.rdbuf();
    EXPECT_EQ(ss.str(), "SENTINEL_FST_BYTES");
  }

  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}

#endif  // SVPP_HAS_TCL

}  // namespace
